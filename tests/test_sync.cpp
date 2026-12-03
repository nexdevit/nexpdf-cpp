// Unit tests of nexdevit::nexpdf::Sync (include/nexpdf/sync.hpp) against a scripted HTTP / SSE /
// WebSocket server on 127.0.0.1 and a stub engine: JSON, the SSE parser, the RFC 6455 helpers,
// echo skipping, seq handling, pushes over POST and over the socket, presence, reconnects, final
// refusals and the WebSocket -> SSE fallback. Merge rules are tested in Rust; the real engine runs
// in scripts/sync-e2e.sh cpp (tests/sync_e2e.cpp).
#include <csignal>
#include "nexpdf/sync.hpp"

#include <iostream>
#include <list>

#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

namespace nx = nexdevit::nexpdf;
using nx::json::Value;

#define CHECK(c)                                                                     \
    do {                                                                             \
        if (!(c)) {                                                                  \
            std::cerr << __FILE__ << ":" << __LINE__ << ": check failed: " #c "\n"; \
            std::exit(1);                                                            \
        }                                                                            \
    } while (0)

template <class F>
static void until(F cond, const char* what) {
    for (int i = 0; i < 500; ++i) {
        if (cond()) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    std::cerr << "timed out waiting for " << what << "\n";
    std::exit(1);
}

// ── stub engine ──

struct StubEngine : nx::SyncEngine {
    std::mutex m;
    std::string client_id;
    std::vector<Value> applied, pending;
    uint64_t clock = 0;

    void set_client_id(const std::string& id) override {
        std::lock_guard<std::mutex> g(m);
        client_id = id;
    }
    std::string export_local_json(uint64_t since) override {
        std::lock_guard<std::mutex> g(m);
        Value out = Value::array();
        for (auto& c : pending)
            if (static_cast<uint64_t>(c.get("version")->num("lamport")) > since) out.push(c);
        Value set = Value::object();
        set.set("format", "nexpdf-sync/2");
        set.set("client", client_id);
        set.set("clock", clock);
        set.set("changes", out);
        return nx::json::write(set);
    }
    std::string apply_json(const std::string& j) override {
        Value set = nx::json::parse(j);
        Value ids = Value::array(), conflicts = Value::array();
        for (auto& c : set.arr("changes")) {
            ids.push(c.str("id"));
            auto d = c.get("data");
            if (d && d->get("conflict") && d->get("conflict")->is_true()) {
                Value x = Value::object();
                x.set("id", c.str("id"));
                conflicts.push(x);
            }
            if (d && d->get("fail")) throw nx::Error("engine refused");
        }
        {
            std::lock_guard<std::mutex> g(m);
            applied.push_back(set);
        }
        Value r = Value::object();
        r.set("ok", true);
        r.set("applied", ids);
        r.set("conflicts", conflicts);
        return nx::json::write(r);
    }
    void edit(const std::string& id) {
        std::lock_guard<std::mutex> g(m);
        ++clock;
        pending.push_back(change(id, client_id, clock));
    }
    size_t applied_count() {
        std::lock_guard<std::mutex> g(m);
        return applied.size();
    }
    static Value change(const std::string& id, const std::string& client, uint64_t lamport, bool conflict = false, bool fail = false) {
        Value v = Value::object();
        v.set("lamport", lamport);
        v.set("client", client);
        Value data = Value::object();
        data.set("page", 0);
        if (conflict) data.set("conflict", true);
        if (fail) data.set("fail", true);
        Value c = Value::object();
        c.set("id", id);
        c.set("type", "annotation");
        c.set("version", v);
        c.set("deleted", false);
        c.set("data", data);
        return c;
    }
};

// ── scripted server ──

/// A message queue a connection thread drains; "END" ends the response / socket.
struct Queue {
    std::mutex m;
    std::condition_variable cv;
    std::list<std::string> items;
    void push(std::string s) {
        {
            std::lock_guard<std::mutex> g(m);
            items.push_back(std::move(s));
        }
        cv.notify_all();
    }
    std::optional<std::string> pop(int ms) {
        std::unique_lock<std::mutex> g(m);
        if (!cv.wait_for(g, std::chrono::milliseconds(ms), [this] { return !items.empty(); })) return std::nullopt;
        std::string s = items.front();
        items.pop_front();
        return s;
    }
};

static std::string ws_frame(int opcode, const std::string& payload, bool fin = true) {
    std::string f;
    f += static_cast<char>((fin ? 0x80 : 0) | opcode);
    size_t n = payload.size();
    if (n < 126) {
        f += static_cast<char>(n);
    } else if (n <= 0xFFFF) {
        f += static_cast<char>(126);
        f += static_cast<char>(n >> 8);
        f += static_cast<char>(n & 0xFF);
    } else {
        f += static_cast<char>(127);
        for (int k = 7; k >= 0; --k) f += static_cast<char>((static_cast<uint64_t>(n) >> (8 * k)) & 0xFF);
    }
    return f + payload;
}

static std::string event_json(const std::string& event, const std::string& data) { return "{\"event\":\"" + event + "\",\"data\":" + data + "}"; }

class FakeServer {
public:
    enum class Ws { Refuse, Accept };
    std::atomic<int> stream_status{200}, ws_status{404};
    std::atomic<bool> fail_push{false};
    Ws ws_mode = Ws::Refuse;

    std::mutex m;
    std::vector<std::unique_ptr<Queue>> streams, sockets;
    std::vector<std::string> stream_queries, ws_queries, auth_headers, ws_protocols, presence, socket_texts, pongs;
    std::vector<Value> pushes;

    FakeServer() {
        listen_ = ::socket(AF_INET, SOCK_STREAM, 0);
        int one = 1;
        ::setsockopt(listen_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        CHECK(::bind(listen_, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0);
        CHECK(::listen(listen_, 16) == 0);
        socklen_t len = sizeof a;
        ::getsockname(listen_, reinterpret_cast<sockaddr*>(&a), &len);
        port_ = ntohs(a.sin_port);
        accept_ = std::thread([this] { accept_loop(); });
    }
    ~FakeServer() { stop(); }

    std::string url() const { return "http://127.0.0.1:" + std::to_string(port_) + "/s/abc/"; }

    void stop() {
        if (stopped_.exchange(true)) return;
        ::shutdown(listen_, SHUT_RDWR);
        ::close(listen_);
        {
            std::lock_guard<std::mutex> g(m);
            for (int fd : fds_) ::shutdown(fd, SHUT_RDWR);
            for (auto& q : streams) q->push("END");
            for (auto& q : sockets) q->push("END");
        }
        accept_.join();
        for (auto& t : workers_) t.join();
    }

    Queue& stream(size_t i) {
        until([&] { std::lock_guard<std::mutex> g(m); return streams.size() > i; }, "stream");
        std::lock_guard<std::mutex> g(m);
        return *streams[i];
    }
    Queue& socket(size_t i) {
        until([&] { std::lock_guard<std::mutex> g(m); return sockets.size() > i; }, "socket");
        std::lock_guard<std::mutex> g(m);
        return *sockets[i];
    }
    void send(size_t i, const std::string& event, const std::string& data) { stream(i).push("event: " + event + "\r\ndata: " + data + "\r\n\r\n"); }
    void ws_send(size_t i, const std::string& event, const std::string& data) { socket(i).push(ws_frame(0x1, event_json(event, data))); }
    template <class T>
    size_t count(const std::vector<T>& v) {
        std::lock_guard<std::mutex> g(m);
        return v.size();
    }
    template <class T>
    T at(const std::vector<T>& v, size_t i) {
        std::lock_guard<std::mutex> g(m);
        return v.at(i);
    }

private:
    void accept_loop() {
        for (;;) {
            int fd = ::accept(listen_, nullptr, nullptr);
            if (fd < 0) return;
            int one = 1;
#ifdef SO_NOSIGPIPE
            ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
            (void)one;
            std::lock_guard<std::mutex> g(m);
            if (stopped_) {
                ::close(fd);
                return;
            }
            fds_.push_back(fd);
            workers_.emplace_back([this, fd] { serve(fd); });
        }
    }

    static void put(int fd, const std::string& s) {
        size_t off = 0;
        while (off < s.size()) {
#ifdef MSG_NOSIGNAL
            ssize_t w = ::send(fd, s.data() + off, s.size() - off, MSG_NOSIGNAL);  // a closed peer is an error, not SIGPIPE
#else
            ssize_t w = ::send(fd, s.data() + off, s.size() - off, 0);  // SO_NOSIGPIPE is set on accept
#endif
            if (w <= 0) throw std::runtime_error("send");
            off += static_cast<size_t>(w);
        }
    }

    static void reply(int fd, int code, const std::string& body, const std::string& extra = "") {
        put(fd, "HTTP/1.1 " + std::to_string(code) + " X\r\nContent-Length: " + std::to_string(body.size()) + "\r\n" + extra + "Connection: close\r\n\r\n" + body);
    }

    void serve(int fd) {
        try {
            nx::net::TcpConnection conn(::dup(fd));
            nx::net::Reader r(conn);
            std::string line = r.line();
            std::string path = line.substr(line.find(' ') + 1);
            path = path.substr(0, path.find(' '));
            std::string query = path.find('?') == std::string::npos ? "" : path.substr(path.find('?') + 1);
            path = path.substr(0, path.find('?'));
            std::map<std::string, std::string> h;
            for (std::string l; !(l = r.line()).empty();) {
                auto c = l.find(':');
                h[nx::net::lower(l.substr(0, c))] = nx::net::trim(l.substr(c + 1));
            }
            std::string body(std::strtoul(h["content-length"].c_str(), nullptr, 10), '\0');
            if (!body.empty()) r.exact(reinterpret_cast<uint8_t*>(&body[0]), body.size());
            const std::string p = "/s/abc/api/sync/";
            if (path == p + "ws") return websocket(fd, r, query, h);
            if (path == p + "stream") return sse(fd, query, h);
            if (path == p + "push") {
                Value set = nx::json::parse(body);
                Value ids = Value::array();
                for (auto& c : set.arr("changes")) ids.push(c.str("id"));
                size_t n;
                {
                    std::lock_guard<std::mutex> g(m);
                    pushes.push_back(set);
                    n = pushes.size();
                }
                Value res = Value::object();
                res.set("ok", !fail_push);
                res.set("seq", 10 + n);
                res.set("applied", ids);
                res.set("conflicts", Value::array());
                if (fail_push) res.set("error", "boom");
                return reply(fd, fail_push ? 500 : 200, nx::json::write(res));
            }
            if (path == p + "presence") {
                {
                    std::lock_guard<std::mutex> g(m);
                    presence.push_back(body);
                }
                return reply(fd, 200, "{\"ok\":true}");
            }
            if (path == p + "document") return reply(fd, 200, "%PDF-1.7 fake", "X-Sync-Seq: 42\r\n");
            reply(fd, 404, "no");
        } catch (const std::exception&) {
            // client went away
        }
    }

    void sse(int fd, const std::string& query, std::map<std::string, std::string>& h) {
        Queue* q;
        {
            std::lock_guard<std::mutex> g(m);
            stream_queries.push_back(query);
            auth_headers.push_back(h["authorization"]);
            if (stream_status != 200) {
                q = nullptr;
            } else {
                streams.push_back(std::make_unique<Queue>());
                q = streams.back().get();
            }
        }
        if (!q) return reply(fd, stream_status, "no");
        put(fd, "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nTransfer-Encoding: chunked\r\n\r\n");
        auto chunk = [&](const std::string& s) {
            char size[16];
            std::snprintf(size, sizeof size, "%zx\r\n", s.size());
            put(fd, size + s + "\r\n");
        };
        chunk(": hi\n\n");
        for (;;) {
            auto msg = q->pop(5000);
            if (!msg) msg = ": ping\n\n";
            if (*msg == "END") break;
            // Split a message over two chunks to exercise the decoder.
            size_t half = msg->size() / 2;
            chunk(msg->substr(0, half));
            chunk(msg->substr(half));
        }
        put(fd, "0\r\n\r\n");
        ::shutdown(fd, SHUT_RDWR);
    }

    void websocket(int fd, nx::net::Reader& r, const std::string& query, std::map<std::string, std::string>& h) {
        {
            std::lock_guard<std::mutex> g(m);
            ws_queries.push_back(query);
            ws_protocols.push_back(h["sec-websocket-protocol"]);
            auth_headers.push_back(h["authorization"]);
        }
        if (ws_mode == Ws::Refuse) return reply(fd, ws_status, "no");
        put(fd, "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: " +
                    nx::net::websocket_accept(h["sec-websocket-key"]) + "\r\nSec-WebSocket-Protocol: nexpdf-sync\r\n\r\n");
        Queue* q;
        {
            std::lock_guard<std::mutex> g(m);
            sockets.push_back(std::make_unique<Queue>());
            q = sockets.back().get();
        }
        std::mutex wm;
        std::atomic<bool> done{false};
        std::thread reader([&] {
            try {
                for (;;) {
                    uint8_t hd[2];
                    r.exact(hd, 2);
                    int op = hd[0] & 0x0F;
                    CHECK(hd[1] & 0x80);  // clients mask
                    uint64_t len = hd[1] & 0x7F;
                    if (len == 126) {
                        uint8_t b[2];
                        r.exact(b, 2);
                        len = static_cast<uint64_t>(b[0]) << 8 | b[1];
                    } else if (len == 127) {
                        uint8_t b[8];
                        r.exact(b, 8);
                        len = 0;
                        for (uint8_t x : b) len = len << 8 | x;
                    }
                    uint8_t mask[4];
                    r.exact(mask, 4);
                    std::string pl(static_cast<size_t>(len), '\0');
                    if (len) r.exact(reinterpret_cast<uint8_t*>(&pl[0]), pl.size());
                    for (size_t k = 0; k < pl.size(); ++k) pl[k] = static_cast<char>(pl[k] ^ mask[k % 4]);
                    if (op == 0x8) break;
                    if (op == 0xA) {
                        std::lock_guard<std::mutex> g(m);
                        pongs.push_back(pl);
                        continue;
                    }
                    Value msg = nx::json::parse(pl);
                    {
                        std::lock_guard<std::mutex> g(m);
                        socket_texts.push_back(pl);
                    }
                    if (msg.str("type") == "push") {
                        Value ids = Value::array();
                        for (auto& c : msg.get("changes")->arr("changes")) ids.push(c.str("id"));
                        Value d = Value::object();
                        d.set("id", msg.num("id"));
                        d.set("ok", !fail_push);
                        d.set("status", fail_push ? 403 : 200);
                        d.set("applied", ids);
                        d.set("conflicts", Value::array());
                        if (fail_push) d.set("error", "read-only");
                        std::lock_guard<std::mutex> g(wm);
                        put(fd, ws_frame(0x1, event_json("pushed", nx::json::write(d))));
                    }
                }
            } catch (const std::exception&) {
            }
            done = true;
            q->push("END");
        });
        try {
            for (;;) {
                auto msg = q->pop(200);
                if (!msg) continue;
                if (*msg == "END") break;
                std::lock_guard<std::mutex> g(wm);
                put(fd, *msg);
            }
            if (!done) {
                std::lock_guard<std::mutex> g(wm);
                put(fd, ws_frame(0x8, std::string("\x03\xe8", 2)));
            }
        } catch (const std::exception&) {
        }
        ::shutdown(fd, SHUT_RDWR);
        reader.join();
    }

    int listen_ = -1;
    uint16_t port_ = 0;
    std::atomic<bool> stopped_{false};
    std::thread accept_;
    std::vector<std::thread> workers_;
    std::vector<int> fds_;
};

// ── tests ──

static void test_json() {
    Value v = nx::json::parse(" {\"a\":[1,-2.5,true,null,\"x\\\"\\u00e9\\n\\ud83d\\ude00\"],\"b\":{}} ");
    CHECK(nx::json::write(v) == "{\"a\":[1,-2.5,true,null,\"x\\\"\xc3\xa9\\n\xf0\x9f\x98\x80\"],\"b\":{}}");
    CHECK(nx::json::parse("{\"n\":18446744073709551615}").get("n")->as_uint() == 18446744073709551615ULL);
    CHECK(nx::json::write(nx::json::parse("{\"n\":18446744073709551615}")) == "{\"n\":18446744073709551615}");
    bool threw = false;
    try {
        nx::json::parse("{\"a\":1,}");
    } catch (const nx::Error&) {
        threw = true;
    }
    CHECK(threw);
    CHECK(nx::json::write(Value(5.0)) == "5" && nx::json::write(Value(1.5)) == "1.5");
}

static void test_helpers() {
    // RFC 6455 section 1.3.
    CHECK(nx::net::websocket_accept("dGhlIHNhbXBsZSBub25jZQ==") == "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");
    const uint8_t b[] = {1, 2};
    CHECK(nx::net::base64(b, 2) == "AQI=" && nx::net::base64(b, 1) == "AQ==");
    auto u = nx::net::Url::parse("https://example.com:8443/s/abc?x=1#frag");
    CHECK(u.tls && u.host == "example.com" && u.port == 8443 && u.target == "/s/abc?x=1" && u.host_header() == "example.com:8443");
    auto w = nx::net::Url::parse("ws://[::1]/");
    CHECK(!w.tls && w.host == "::1" && w.port == 80 && w.host_header() == "[::1]");
    CHECK(nx::net::form_encode("Me Too/é") == "Me+Too%2F%C3%A9");
}

static void test_sse_parser() {
    std::vector<std::string> got;
    nx::Sync::SseParser p([&](const std::string& e, const std::string& d) { got.push_back(e + "|" + d); });
    for (const char* l : {"event: changes", "data: {\"a\":1}", "", ": ping", "", "data: l1", "data:l2", "", "event:x"}) p.line(l);
    CHECK(got.size() == 2 && got[0] == "changes|{\"a\":1}" && got[1] == "message|l1\nl2");
}

static void test_hello_resets_seq() {
    nx::Sync::Options o;
    o.url = "http://127.0.0.1:1/s/abc";
    o.since = 10;
    auto e = std::make_shared<StubEngine>();
    nx::Sync s(e, o);
    CHECK(s.client_id().size() == 36 && e->client_id == s.client_id());
    s.handle_event("hello", "{\"seq\":12}");
    CHECK(s.seq() == 10);
    s.handle_event("hello", "{\"seq\":3}");
    CHECK(s.seq() == 0);
    // A batch the engine refuses does not advance seq.
    s.handle_event("changes", "{\"seq\":9,\"changes\":[" + nx::json::write(StubEngine::change("z", "bob", 1, false, true)) + "]}");
    CHECK(s.seq() == 0);
    s.handle_event("reload", "{\"seq\":20}");
    CHECK(s.seq() == 20);
}

static void test_sse_presence_and_echoes() {
    FakeServer server;  // no WebSocket endpoint: Auto falls back to SSE
    auto engine = std::make_shared<StubEngine>();
    nx::Sync::Options o;
    o.url = server.url();
    o.client_id = "me";
    o.name = "Me Too";
    o.token = "nxt_1";
    o.flush_interval = std::chrono::milliseconds(0);
    std::mutex lm;
    std::vector<std::string> remote, conflicts;
    std::vector<std::vector<nx::Sync::Peer>> peers;
    nx::Sync::Listener l;
    l.on_remote = [&](const std::string& r, size_t) { std::lock_guard<std::mutex> g(lm); remote.push_back(r); };
    l.on_conflict = [&](const std::string& c) { std::lock_guard<std::mutex> g(lm); conflicts.push_back(c); };
    l.on_presence = [&](const std::vector<nx::Sync::Peer>& p) { std::lock_guard<std::mutex> g(lm); peers.push_back(p); };
    auto sizeof_ = [&](auto& v) { std::lock_guard<std::mutex> g(lm); return v.size(); };
    {
        nx::Sync sync(engine, o, l);
        CHECK(engine->client_id == "me");
        CHECK(!sync.connect(std::chrono::milliseconds(0)));
        server.send(0, "hello", "{\"seq\":3,\"clock\":2,\"client\":\"me\"}");
        CHECK(sync.wait_online(std::chrono::seconds(5)));
        CHECK(sync.transport() == nx::Sync::Transport::Sse);
        CHECK(server.at(server.ws_protocols, 0) == "nexpdf-sync, bearer.nxt_1");
        CHECK(server.at(server.ws_queries, 0) == "since=0&client=me&name=Me+Too");
        CHECK(server.at(server.stream_queries, 0) == "since=0&client=me&name=Me+Too");
        CHECK(server.at(server.auth_headers, 1) == "Bearer nxt_1");

        Value batch = Value::object();
        batch.set("client", "bob");
        batch.set("seq", 5);
        Value ch = Value::array();
        ch.push(StubEngine::change("a1", "bob", 4));
        ch.push(StubEngine::change("a2", "me", 3));
        batch.set("changes", ch);
        server.send(0, "changes", nx::json::write(batch));
        until([&] { return sizeof_(remote) == 1; }, "remote");
        {
            std::lock_guard<std::mutex> g(engine->m);
            auto& got = engine->applied.at(0).arr("changes");
            CHECK(got.size() == 1 && got[0].str("id") == "a1");
            CHECK(engine->applied.at(0).str("client") == "bob");  // the rest of the set is kept
        }
        until([&] { return sync.seq() == 5; }, "seq 5");

        server.send(0, "changes", "{\"client\":\"me\",\"seq\":6,\"changes\":[" + nx::json::write(StubEngine::change("a3", "me", 5)) + "]}");
        until([&] { return sync.seq() == 6; }, "seq 6");
        CHECK(engine->applied_count() == 1);  // an echo applies nothing

        server.send(0, "changes", "{\"client\":\"carol\",\"seq\":7,\"changes\":[" + nx::json::write(StubEngine::change("a4", "carol", 9, true)) + "]}");
        until([&] { return sizeof_(conflicts) == 1; }, "conflict");

        server.send(0, "presence", "{\"peers\":[{\"client\":\"me\"},{\"client\":\"bob\",\"name\":\"Bob\",\"page\":2,\"cursor\":{\"x\":1.5,\"y\":2}}]}");
        until([&] { return sizeof_(peers) == 1; }, "presence");
        auto ps = sync.peers();
        CHECK(ps.size() == 1 && ps[0].client == "bob" && ps[0].name == "Bob" && ps[0].page == 2 && ps[0].cursor && (*ps[0].cursor)[0] == 1.5);

        sync.set_presence(4, std::array<double, 2>{5, 6});
        CHECK(server.at(server.presence, 0) == "{\"client\":\"me\",\"name\":\"Me Too\",\"color\":\"\",\"page\":4,\"cursor\":{\"x\":5,\"y\":6}}");
        sync.set_presence(1);
        CHECK(server.at(server.presence, 1).find("\"cursor\":null") != std::string::npos);

        auto pdf = sync.download_document();
        CHECK(std::string(pdf.begin(), pdf.end()) == "%PDF-1.7 fake" && sync.seq() == 42);
        uint64_t seq = 0;
        pdf = nx::Sync::download_document(o, &seq);
        CHECK(pdf.size() == 13 && seq == 42);
        sync.close();
        CHECK(sync.status() == nx::Sync::Status::Closed && !sync.transport());
    }
    server.stop();
}

static void test_flush() {
    FakeServer server;
    auto engine = std::make_shared<StubEngine>();
    nx::Sync::Options o;
    o.url = server.url();
    o.client_id = "me";
    o.flush_interval = std::chrono::milliseconds(0);
    nx::Sync sync(engine, o);
    CHECK(!sync.flush() && server.count(server.pushes) == 0);
    engine->edit("x1");
    engine->edit("x2");
    auto r = sync.flush();
    CHECK(r && nx::json::write(*nx::json::parse(*r).get("applied")) == "[\"x1\",\"x2\"]");
    CHECK(sync.pushed_clock() == 2 && !sync.flush());
    engine->edit("x3");
    server.fail_push = true;
    bool threw = false;
    try {
        sync.flush();
    } catch (const nx::Error& e) {
        threw = std::string(e.what()).find("HTTP 500") != std::string::npos && std::string(e.what()).find("boom") != std::string::npos && e.code() == 500;
    }
    CHECK(threw && sync.pushed_clock() == 2);
    server.fail_push = false;
    r = sync.flush();
    CHECK(r && nx::json::write(*nx::json::parse(*r).get("applied")) == "[\"x3\"]" && sync.pushed_clock() == 3);
}

static void test_reconnect_and_fatal() {
    FakeServer server;
    nx::Sync::Options o;
    o.url = server.url();
    o.client_id = "me";
    o.flush_interval = std::chrono::milliseconds(0);
    o.reconnect_delay = std::chrono::milliseconds(20);
    o.transport = nx::Sync::Transport::Sse;
    std::mutex lm;
    std::vector<nx::Sync::Status> statuses;
    nx::Sync::Listener l;
    l.on_status = [&](nx::Sync::Status s) { std::lock_guard<std::mutex> g(lm); statuses.push_back(s); };
    {
        nx::Sync sync(std::make_shared<StubEngine>(), o, l);
        sync.connect(std::chrono::milliseconds(0));
        server.send(0, "hello", "{\"seq\":0}");
        CHECK(sync.wait_online(std::chrono::seconds(5)));
        server.send(0, "changes", "{\"client\":\"bob\",\"seq\":8,\"changes\":[]}");
        until([&] { return sync.seq() == 8; }, "seq 8");
        server.stream(0).push("END");
        server.send(1, "hello", "{\"seq\":8}");
        until([&] { std::lock_guard<std::mutex> g(lm); return sync.status() == nx::Sync::Status::Online && statuses.size() >= 5; }, "online again");
        CHECK(server.at(server.stream_queries, 1).rfind("since=8&", 0) == 0);
        CHECK(server.count(server.ws_queries) == 0);  // forced SSE never tries the socket
        {
            std::lock_guard<std::mutex> g(lm);
            using S = nx::Sync::Status;
            std::vector<S> want = {S::Connecting, S::Online, S::Offline, S::Connecting, S::Online};
            CHECK(std::vector<S>(statuses.begin(), statuses.begin() + 5) == want);
        }
    }

    server.stream_status = 401;
    std::vector<std::string> errors;
    nx::Sync::Listener dl;
    dl.on_error = [&](const nx::Error& e) { std::lock_guard<std::mutex> g(lm); errors.push_back(e.what()); };
    nx::Sync denied(std::make_shared<StubEngine>(), o, dl);
    size_t before = server.count(server.stream_queries);
    CHECK(!denied.connect(std::chrono::seconds(5)));
    CHECK(denied.status() == nx::Sync::Status::Closed);
    {
        std::lock_guard<std::mutex> g(lm);
        CHECK(!errors.empty() && errors[0].find("HTTP 401") != std::string::npos);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK(server.count(server.stream_queries) == before + 1);  // a rejected token is not retried

    // Forced WebSocket: a refused upgrade is final too.
    server.ws_status = 403;
    o.transport = nx::Sync::Transport::WebSocket;
    nx::Sync ws_denied(std::make_shared<StubEngine>(), o);
    CHECK(!ws_denied.connect(std::chrono::seconds(5)) && ws_denied.status() == nx::Sync::Status::Closed);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK(server.count(server.ws_queries) == 1);
    server.stop();
}

static void test_websocket() {
    FakeServer server;
    server.ws_mode = FakeServer::Ws::Accept;
    auto engine = std::make_shared<StubEngine>();
    nx::Sync::Options o;
    o.url = server.url();
    o.client_id = "me";
    o.name = "Me";
    o.color = "#FF0000";
    o.flush_interval = std::chrono::milliseconds(0);
    o.reconnect_delay = std::chrono::milliseconds(20);
    std::mutex lm;
    std::vector<std::string> pushed;
    nx::Sync::Listener l;
    l.on_pushed = [&](const std::string& r) { std::lock_guard<std::mutex> g(lm); pushed.push_back(r); };
    {
        nx::Sync sync(engine, o, l);
        sync.connect(std::chrono::milliseconds(0));
        server.ws_send(0, "hello", "{\"seq\":0,\"transport\":\"websocket\"}");
        CHECK(sync.wait_online(std::chrono::seconds(5)));
        CHECK(sync.transport() == nx::Sync::Transport::WebSocket);
        CHECK(server.at(server.ws_queries, 0) == "since=0&client=me&name=Me&color=%23FF0000");
        CHECK(server.at(server.ws_protocols, 0) == "nexpdf-sync");

        // A fragmented message, with a ping in between.
        std::string msg = event_json("changes", "{\"client\":\"bob\",\"seq\":4,\"changes\":[" + nx::json::write(StubEngine::change("w1", "bob", 2)) + "]}");
        server.socket(0).push(ws_frame(0x1, msg.substr(0, 10), false));
        server.socket(0).push(ws_frame(0x9, "hb"));
        server.socket(0).push(ws_frame(0x0, msg.substr(10, 5), false));
        server.socket(0).push(ws_frame(0x0, msg.substr(15), true));
        until([&] { return sync.seq() == 4; }, "seq 4 over the socket");
        CHECK(engine->applied_count() == 1);
        until([&] { return server.count(server.pongs) == 1; }, "pong");
        CHECK(server.at(server.pongs, 0) == "hb");

        // A large message (64-bit length).
        std::string big(70000, 'x');
        server.ws_send(0, "error", "{\"error\":\"" + big + "\"}");
        server.ws_send(0, "changes", "{\"client\":\"bob\",\"seq\":5,\"changes\":[]}");
        until([&] { return sync.seq() == 5; }, "seq 5");

        // Pushes and presence go over the socket.
        engine->edit("p1");
        auto r = sync.flush();
        CHECK(r && nx::json::parse(*r).num("status") == 200 && nx::json::write(*nx::json::parse(*r).get("applied")) == "[\"p1\"]");
        CHECK(sync.pushed_clock() == 1 && server.count(server.pushes) == 0);
        {
            std::lock_guard<std::mutex> g(lm);
            CHECK(pushed.size() == 1);
        }
        server.fail_push = true;
        engine->edit("p2");
        bool threw = false;
        try {
            sync.flush();
        } catch (const nx::Error& e) {
            threw = std::string(e.what()) == "sync push: HTTP 403 read-only" && e.code() == 403;
        }
        CHECK(threw && sync.pushed_clock() == 1);
        server.fail_push = false;
        sync.set_presence(3, std::array<double, 2>{1, 2});
        until([&] { return server.count(server.socket_texts) == 3; }, "presence over the socket");
        CHECK(server.at(server.socket_texts, 2) == "{\"type\":\"presence\",\"client\":\"me\",\"name\":\"Me\",\"color\":\"#FF0000\",\"page\":3,\"cursor\":{\"x\":1,\"y\":2}}");
        CHECK(server.count(server.presence) == 0);

        // The server closes: the client reconnects over the socket and resumes from seq.
        server.socket(0).push("END");
        server.ws_send(1, "hello", "{\"seq\":5}");
        until([&] { return server.count(server.ws_queries) == 2 && sync.status() == nx::Sync::Status::Online; }, "socket reconnect");
        CHECK(server.at(server.ws_queries, 1).rfind("since=5&", 0) == 0);
        CHECK(sync.transport() == nx::Sync::Transport::WebSocket);
        r = sync.flush();
        CHECK(r && sync.pushed_clock() == 2);
    }
    server.stop();
}

static void test_flush_interval() {
    FakeServer server;
    auto engine = std::make_shared<StubEngine>();
    nx::Sync::Options o;
    o.url = server.url();
    o.client_id = "me";
    o.flush_interval = std::chrono::milliseconds(30);
    o.transport = nx::Sync::Transport::Sse;
    nx::Sync sync(engine, o);
    sync.connect(std::chrono::milliseconds(0));
    server.send(0, "hello", "{\"seq\":0}");
    CHECK(sync.wait_online(std::chrono::seconds(5)));
    engine->edit("t1");
    until([&] { return server.count(server.pushes) == 1; }, "periodic push");
    sync.close();
    server.stop();
}

int main() {
    std::signal(SIGPIPE, SIG_IGN);  // the stub server writes to sockets the client may have closed
    test_json();
    test_helpers();
    test_sse_parser();
    test_hello_resets_seq();
    test_sse_presence_and_echoes();
    test_flush();
    test_reconnect_and_fatal();
    test_websocket();
    test_flush_interval();
    std::cout << "nexpdf_sync_test: all passed\n";
    return 0;
}
