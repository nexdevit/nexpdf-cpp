// End-to-end test against the native library. The licensed part runs when NEXPDF_LICENSE holds a key or
// a license.xml path (platform $NEXPDF_PLATFORM, default "server"; app id $NEXPDF_APP_ID, default "sdk-tests").
// The TSA callback part also needs NEXPDF_MOCK_PKI (target/debug/examples/mock_pki_server).
#include "nexpdf.hpp"
#include "nexpdf/sync.hpp"  // net::post for the test TSA

#include <atomic>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>

#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(c)                                                                     \
    do {                                                                             \
        if (!(c)) {                                                                  \
            std::cerr << __FILE__ << ":" << __LINE__ << ": check failed: " #c "\n"; \
            std::exit(1);                                                            \
        }                                                                            \
    } while (0)

template <class F>
static std::string error_of(F f) {
    try {
        f();
    } catch (const nexdevit::nexpdf::Error& e) {
        return e.what();
    }
    return "";
}

static std::string env(const char* name, const char* fallback) {
    const char* v = std::getenv(name);
    return v && *v ? v : fallback;
}

/// The test PKI server: prints one JSON line ({"base","tsa_url",...}) and serves until stdin closes.
struct MockPki {
    pid_t pid = -1;
    int in = -1;
    std::string tsa_url;

    explicit MockPki(const std::string& exe) {
        int to[2], from[2];
        CHECK(::pipe(to) == 0 && ::pipe(from) == 0);
        pid = ::fork();
        CHECK(pid >= 0);
        if (pid == 0) {
            ::dup2(to[0], 0);
            ::dup2(from[1], 1);
            ::close(to[1]);
            ::close(from[0]);
            ::execl(exe.c_str(), exe.c_str(), static_cast<char*>(nullptr));
            ::_exit(127);
        }
        ::close(to[0]);
        ::close(from[1]);
        in = to[1];
        std::string line;
        char c;
        while (::read(from[0], &c, 1) == 1 && c != '\n') line += c;
        ::close(from[0]);
        tsa_url = nexdevit::nexpdf::json::parse(line).str("tsa_url");
        CHECK(!tsa_url.empty());
    }
    ~MockPki() {
        ::close(in);
        int st;
        ::waitpid(pid, &st, 0);
    }
};

static void test_tsa_callback(const std::string& mock_pki, const std::string& fixture) {
    namespace nx = nexdevit::nexpdf;
    MockPki pki(mock_pki);
    std::atomic<int> calls{0};
    nx::set_tsa_callback([&](const std::vector<uint8_t>& req) {
        ++calls;
        auto r = nx::net::post(pki.tsa_url, "application/timestamp-query", std::string(req.begin(), req.end()));
        if (r.status != 200) throw std::runtime_error("TSA: HTTP " + std::to_string(r.status));
        return std::vector<uint8_t>(r.body.begin(), r.body.end());
    });
    auto blank = nx::Document::open(fixture);
    auto signed_pdf = blank.sign_pkcs12({}, std::nullopt, std::string(R"({"name":"Ana","level":"B-T"})"));
    CHECK(calls == 1);
    std::string v = nx::verify_signatures_json(signed_pdf);
    CHECK(v.find(R"("timestamp":true)") != std::string::npos && v.find(R"("timestamp_ok":true)") != std::string::npos);
    auto ts = nx::add_document_timestamp_bytes(signed_pdf, std::nullopt);
    CHECK(calls == 2);
    CHECK(nx::verify_signatures_json(ts).find(R"("document_timestamp":true)") != std::string::npos);

    nx::set_tsa_callback([](const std::vector<uint8_t>&) -> std::vector<uint8_t> { throw std::runtime_error("offline"); });
    CHECK(error_of([&] { nx::add_document_timestamp_bytes(signed_pdf, std::nullopt); }).find("TSA callback failed") != std::string::npos);

    nx::clear_tsa_callback();
    CHECK(error_of([&] { blank.sign_pkcs12({}, std::nullopt, std::string(R"({"name":"Ana","level":"B-T"})")); }).find("tsa_url") != std::string::npos);
    CHECK(calls == 2);
}

int main(int argc, char** argv) {
    std::string fixture = argc > 1 ? argv[1] : "tests/fixtures/sample.pdf";
    CHECK(!nexdevit::nexpdf::version().empty());
    std::string dir = fixture.substr(0, fixture.find_last_of('/') + 1);
    namespace nd = nexdevit::nexpdf::detail;
    CHECK(nd::is_ebook_zip(nd::read_file(dir + "book.epub")));
    CHECK(nd::is_ebook_zip(nd::read_file(dir + "comic.cbz")));
    CHECK(!nd::is_ebook_zip(nd::read_file(dir + "office.docx")));
    CHECK(nd::is_zip(nd::read_file(dir + "office.docx")));
    CHECK(!nd::is_ebook_zip(nd::read_file(fixture)));
    auto doc = nexdevit::nexpdf::Document::open(fixture);
    CHECK(doc.page_count() == 1);
    CHECK(doc.extract_page_text(0).find("Relatório") != std::string::npos);
    CHECK(doc.render_page_png(0, 72).at(0) == 0x89);
    CHECK(doc.page_width(0) > 100);
    CHECK(doc.search_json("Relatório").front() == '[');
    auto pdf = doc.save_bytes();
    CHECK(std::string(pdf.begin(), pdf.begin() + 4) == "%PDF");
    auto lin = doc.save_linearized();
    CHECK(std::string(lin.begin(), lin.begin() + 2048).find("/Linearized") != std::string::npos);
    CHECK(error_of([] { nexdevit::nexpdf::register_standard_font({1, 2, 3}); }).find("font") != std::string::npos);
    CHECK(!error_of([] { nexdevit::nexpdf::Document::open_bytes({'n', 'o'}); }).empty());

    std::string key = env("NEXPDF_LICENSE", "");
    if (key.empty()) {
        CHECK(error_of([&] { doc.add_watermark("DRAFT"); }).find("license") != std::string::npos);
        std::cout << "ok (set NEXPDF_LICENSE to run the licensed part)\n";
        return 0;
    }
    if (std::ifstream f{key}) {
        std::stringstream ss;
        ss << f.rdbuf();
        key = ss.str();
    }
    try {
        nexdevit::nexpdf::activate_license("garbage", "server", "x");
        CHECK(false);
    } catch (const nexdevit::nexpdf::Error& e) {
        CHECK(e.code() < 0);
    }
    CHECK(nexdevit::nexpdf::activate_license(key, env("NEXPDF_PLATFORM", "server"), env("NEXPDF_APP_ID", "sdk-tests")) >= 1);
    CHECK(nexdevit::nexpdf::is_licensed("editor"));
    CHECK(doc.add_blank_page() == 1);
    {
        auto first = doc.extract_pages({0});
        CHECK(first.page_count() == 1);
        CHECK(doc.append_document(first) == 1);
    }
    CHECK(doc.page_count() == 3);
    doc.set_metadata("Relatório SDK", std::nullopt, std::nullopt, std::nullopt);
    CHECK(doc.metadata_json().find("Relatório SDK") != std::string::npos);
    CHECK(doc.add_watermark("DRAFT") == 1);
    doc.encrypt_aes256("user", "owner");
    auto locked = doc.save_bytes();
    CHECK(!error_of([&] { nexdevit::nexpdf::Document::open_bytes(locked); }).empty());
    CHECK(nexdevit::nexpdf::Document::open_bytes(locked, std::string("user")).page_count() == 3);
    CHECK(nexdevit::nexpdf::from_html("<h1>Olá</h1>").page_count() == 1);
    CHECK(nexdevit::nexpdf::Document::open(dir + "book.epub").page_count() >= 1);
    CHECK(nexdevit::nexpdf::Document::open(dir + "comic.cbz").page_count() == 2);
    auto moved = std::move(doc);
    CHECK(!doc && moved);
    std::string mock_pki = env("NEXPDF_MOCK_PKI", "");
    if (mock_pki.empty()) {
        std::cout << "ok (licensed; set NEXPDF_MOCK_PKI to run the TSA callback part)\n";
        return 0;
    }
    test_tsa_callback(mock_pki, fixture);
    std::cout << "ok (licensed, TSA callback)\n";
    return 0;
}
