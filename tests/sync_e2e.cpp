// nexdevit::nexpdf::Sync with the real engine (libnexpdf_ffi) against a running NexPDF WebViewer
// server: WebSocket and SSE clients, annotation and page changes, presence, a late SSE client
// catching up, equal snapshots. Run by scripts/sync-e2e.sh cpp, which starts the server and sets
// NEXPDF_SYNC_E2E_URL and NEXPDF_SYNC_E2E_LICENSE.
#include "nexpdf/sync.hpp"

#include <iostream>

namespace nx = nexdevit::nexpdf;
using nx::json::Value;

static void check(bool cond, const std::string& msg) {
    if (!cond) {
        std::cerr << "FAILED: " << msg << "\n";
        std::exit(1);
    }
}

template <class F>
static void until(const std::string& what, F cond) {
    for (int i = 0; i < 1000; ++i) {
        if (cond()) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(false, "timed out waiting for " + what);
}

struct Client {
    nx::Document doc;
    std::unique_ptr<nx::Sync> sync;

    static nx::Document download(const std::string& url, const std::string& id, uint64_t& seq) {
        nx::Sync::Options probe;
        probe.url = url;
        probe.client_id = id + "-dl";
        return nx::Document::open_bytes(nx::Sync::download_document(probe, &seq));
    }

    Client(const std::string& url, const std::string& id, nx::Sync::Transport transport, uint64_t seq = 0) : doc(download(url, id, seq)) {
        nx::Sync::Options o;
        o.url = url;
        o.client_id = id;
        o.name = id;
        o.since = seq;
        o.flush_interval = std::chrono::milliseconds(0);
        o.reconnect_delay = std::chrono::milliseconds(200);
        o.transport = transport;
        nx::Sync::Listener l;
        l.on_error = [id](const nx::Error& e) { std::cerr << "sync " << id << ": " << e.what() << "\n"; };
        sync = std::make_unique<nx::Sync>(doc, o, l);
        check(sync->connect(std::chrono::seconds(20)), id + " online");
    }
    ~Client() { sync.reset(); }

    template <class F>
    auto locked(F f) {
        std::lock_guard<std::mutex> g(sync->lock());
        return f(doc);
    }
    size_t pages() {
        return locked([](nx::Document& d) { return static_cast<size_t>(d.page_count()); });
    }
    int64_t rotation(size_t page) {
        return locked([&](nx::Document& d) { return nx::json::parse(d.page_view_json(page)).num("rotation", -1); });
    }
    bool has_annotation(size_t page, const std::string& contents) {
        return locked([&](nx::Document& d) {
            if (page >= static_cast<size_t>(d.page_count())) return false;
            Value list = nx::json::parse(d.annotations_json(page));
            for (auto& a : list.items)
                if (a.str("contents") == contents) return true;
            return false;
        });
    }
    std::vector<std::string> state() {
        return locked([](nx::Document& d) {
            std::vector<std::string> out;
            Value snapshot = nx::json::parse(d.sync_snapshot_json());
            for (auto& c : snapshot.arr("changes")) {
                const Value* v = c.get("version");
                const Value* del = c.get("deleted");
                const Value* hash = c.get("hash");
                out.push_back(c.str("id") + " " + std::to_string(v->num("lamport")) + "@" + v->str("client") + " " + (del ? nx::json::write(*del) : "null") +
                              " " + (hash ? nx::json::write(*hash) : "null"));
            }
            std::sort(out.begin(), out.end());
            return out;
        });
    }
};

static std::string join(const std::vector<std::string>& v) {
    std::string s;
    for (auto& x : v) s += "  " + x + "\n";
    return s;
}

int main() {
    const char* url_env = std::getenv("NEXPDF_SYNC_E2E_URL");
    if (!url_env || !*url_env) {
        std::cout << "sync_e2e: skipped (set NEXPDF_SYNC_E2E_URL; scripts/sync-e2e.sh cpp)\n";
        return 0;
    }
    std::string url = url_env;
    if (const char* lic = std::getenv("NEXPDF_SYNC_E2E_LICENSE")) {
        auto key = nx::detail::read_file(lic);
        check(nx::activate_license(std::string(key.begin(), key.end()), "server", "nexpdf-webviewer") >= 1, "license");
    }
    using T = nx::Sync::Transport;
    Client alice(url, "alice-cpp", T::Auto);
    Client bob(url, "bob-cpp", T::WebSocket);
    check(alice.sync->transport() == T::WebSocket, "Auto picks the socket");
    check(bob.sync->transport() == T::WebSocket, "socket");
    size_t pages0 = alice.pages();

    // Alice annotates, rotates page 0 and adds a page; Bob gets all three over his socket.
    alice.locked([](nx::Document& d) {
        check(d.add_annotation(0, std::string("Square"), std::string("#FF0000"), 1, std::string("from cpp"), 50, 50, 150, 120) == 1, "annotate");
        check(d.rotate_page(0, 90) == 1, "rotate");
        d.add_blank_page();
        return 0;
    });
    auto pushed = alice.sync->flush();
    check(pushed && nx::json::parse(*pushed).arr("errors").empty(), "push: " + pushed.value_or("(nothing)"));
    until("Bob has Alice's edits", [&] { return bob.pages() == pages0 + 1 && bob.rotation(0) == 90 && bob.has_annotation(0, "from cpp"); });

    // Bob deletes the new page; Alice follows.
    bob.locked([&](nx::Document& d) { return check(d.delete_page(pages0) == 1, "delete page"), 0; });
    check(bob.sync->flush().has_value(), "bob pushed the delete");
    until("Alice lost the page", [&] { return alice.pages() == pages0; });

    // Presence over the socket.
    bob.sync->set_presence(0, std::array<double, 2>{10, 20});
    until("Alice sees Bob", [&] {
        for (auto& p : alice.sync->peers())
            if (p.client == "bob-cpp" && p.cursor && (*p.cursor)[1] == 20) return true;
        return false;
    });

    // A late SSE client catches up and pushes over POST.
    Client carol(url, "carol-cpp", T::Sse);
    check(carol.sync->transport() == T::Sse, "SSE");
    until("Carol caught up", [&] { return carol.pages() == pages0 && carol.rotation(0) == 90 && carol.has_annotation(0, "from cpp"); });
    carol.locked([](nx::Document& d) { return check(d.rotate_page(0, 180) == 1, "rotate"), 0; });
    check(carol.sync->flush().has_value(), "carol pushed");
    until("the rotation reached the socket clients", [&] { return alice.rotation(0) == 270 && bob.rotation(0) == 270; });

    // Carol sees Bob's presence too (sent before she joined, replayed to her).
    until("Carol sees Bob", [&] {
        for (auto& p : carol.sync->peers())
            if (p.client == "bob-cpp") return true;
        return false;
    });

    auto a = alice.state(), b = bob.state(), c = carol.state();
    check(!a.empty(), "snapshot has records");
    check(a == b, "alice = bob:\n" + join(a) + "vs\n" + join(b));
    check(a == c, "alice = carol:\n" + join(a) + "vs\n" + join(c));
    std::cout << "sync_e2e (C++): all passed (" << a.size() << " records)\n";
    return 0;
}
