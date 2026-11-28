// End-to-end test against the native library. The licensed part runs when NEXPDF_LICENSE holds a key or
// a license.xml path (platform $NEXPDF_PLATFORM, default "server"; app id $NEXPDF_APP_ID, default "sdk-tests").
#include "nexpdf.hpp"

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>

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
    std::cout << "ok (licensed)\n";
    return 0;
}
