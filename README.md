# NexPDF for C++ (`nexpdf.hpp`)

> This repository holds the open-source (MIT) bindings of **NexPDF**, a commercial PDF SDK.
> The NexPDF engine it calls is proprietary and distributed separately as binaries; viewing works
> without a key, and every other feature needs a NexPDF license key. The engine for each release is
> attached to this repository's [Releases](../../releases). Synced from the NexPDF source tree at
> commit `b61e37f`.


A header-only C++17 layer over the C ABI (`crates/nexpdf-ffi/include/nexpdf.h`) with RAII and
exceptions. All 121 C functions are available, generated from the header by `scripts/gen_sdks.py`
into `include/nexpdf/generated_*.inc`: those that take a document are methods of
`nexdevit::nexpdf::Document`, the rest are functions in namespace `nexdevit::nexpdf`. Options and results are the same
JSON strings as in every NexPDF SDK. C programs use `nexpdf.h` directly.

## Native library

```bash
cargo build --release -p nexpdf-ffi     # target/release: shared and static library
```

## CMake

```cmake
add_subdirectory(path/to/nexpdf-cpp)
target_link_libraries(app PRIVATE nexdevit::nexpdf)
```

The engine is found, in this order, in `NEXPDF_LIB_DIR` (the folder holding `libnexpdf_ffi`),
`NEXPDF_ROOT/lib` (`NEXPDF_ROOT` is an unpacked `nexpdf-ffi-<version>-<platform>` release, which
also provides `include/nexpdf.h`), `./lib`, then `target/release` of the NexPDF source tree. Pass
them with `-D` or set them in the environment:

```bash
cmake -S . -B build -DNEXPDF_ROOT=/opt/nexpdf-ffi-1.0.0-macos-universal
```

`-DNEXPDF_STATIC=ON` links `libnexpdf_ffi.a` (with the system libraries it needs) for a binary with
no run-time dependency. Without CMake: add `sdks/cpp/include` and `crates/nexpdf-ffi/include` to
the include path and link `-lnexpdf_ffi`. On macOS the shared library's install name is
`@rpath/libnexpdf_ffi.dylib`, so add an rpath to where you ship it.

## Quick start

```cpp
#include <nexpdf.hpp>

nexdevit::nexpdf::activate_license(read_text("license.xml"), "server", "com.acme.app");

auto doc = nexdevit::nexpdf::Document::open("contract.pdf");            // or open_bytes(bytes, password)
std::cout << doc.page_count() << " pages\n";
std::vector<uint8_t> png = doc.render_page_png(0, 144);
std::string text = doc.extract_page_text(0);
doc.fill_form_field("quantity", "4");   // runs keystroke, validate and calculate scripts
doc.set_metadata("Q3 report");          // trailing optional strings default to std::nullopt (NULL)
doc.save("out.pdf", /*linearized=*/true);

auto pdf = nexdevit::nexpdf::from_html("<h1>Invoice</h1>");
std::string report = nexdevit::nexpdf::verify_signatures_json(signed_bytes);
```

## Conventions

- Failures throw `nexdevit::nexpdf::Error` (a `std::runtime_error`) with the engine's message;
  `activate_license` sets `code()` (-1 … -7) for a rejected key.
- Byte buffers are `std::vector<uint8_t>`, page lists `std::vector<uint32_t>`.
- `Document` is move-only and frees itself; using a moved-from document throws `std::logic_error`.
  `handle()` gives the C pointer for direct calls. One document per thread at a time; `copy()`
  gives an independent one.
- Without a license the SDK is view-only and renders carry a watermark;
  `nexdevit::nexpdf::license_status_json()` and `nexdevit::nexpdf::is_licensed("forms")` tell what is unlocked.

## Time-stamp authority callback

`set_tsa_callback` gives NexPDF a time-stamp authority of your own (an HSM-backed TSA, a TSA
behind your proxy, a client with your TLS settings). It is used by `sign_pkcs12` /
`complete_external_signature` with `"level"` B-T, B-LT or B-LTA and by
`add_document_timestamp(_bytes)` when no `"tsa_url"` is given (`"tsa_url"` always wins):

```cpp
nexdevit::nexpdf::set_tsa_callback([](const std::vector<uint8_t>& request) {
    // POST the DER TimeStampReq (Content-Type: application/timestamp-query) to your TSA and
    // return the DER TimeStampResp.
    return my_http_post("https://tsa.example.com", "application/timestamp-query", request);
});
auto signed_pdf = doc.sign_pkcs12(p12, password, std::string(R"({"name":"Ana","level":"B-T"})"));
nexdevit::nexpdf::clear_tsa_callback();
```

The callback is process-wide and may run on any thread that calls NexPDF; it must not call
`set_tsa_callback`. If it throws, the NexPDF call fails with "TSA callback failed (code 1)" (an
empty answer gives code 2).

## Real-time collaboration (`nexpdf/sync.hpp`)

`nexdevit::nexpdf::Sync` keeps a document in sync with a NexPDF WebViewer session (protocol:
`crates/nexpdf-annot/SYNC.md`), like the web, Node.js, Swift and Android clients. It is a separate
header so that `nexpdf.hpp` stays free of networking; link `nexdevit::nexpdf_sync` (adds threads).

```cpp
#include <nexpdf/sync.hpp>
namespace nx = nexdevit::nexpdf;

nx::Sync::Options o;
o.url = "http://viewer.local:8080/s/abc";   // the viewer session
o.token = "nxt_…";                           // Authorization: Bearer / bearer.<token> subprotocol
o.name = "Ana";
o.color = "#E91E63";
nx::Sync::Listener on;
on.on_remote = [](const std::string& report, size_t n) { /* redraw */ };
on.on_presence = [](const std::vector<nx::Sync::Peer>& peers) { /* cursors */ };
on.on_error = [](const nx::Error& e) { std::cerr << e.what() << "\n"; };

auto doc = nx::Document::open_bytes(nx::Sync::download_document(o, &o.since));  // and its seq
nx::Sync sync(doc, o, on);                   // doc must outlive sync
sync.connect();                              // waits up to 15 s for the server's hello
{
    std::lock_guard<std::mutex> g(sync.lock());   // every engine call holds this lock
    doc.add_annotation(0, std::string("Square"), std::string("#FF0000"), 1, std::string("hi"), 50, 50, 150, 120);
}
sync.flush();                                // else pushed within flush_interval (1 s)
sync.set_presence(0, std::array<double, 2>{120, 300});
```

- Options: `url`, `client_id` (random UUID), `name`, `color`, `token`, `since`, `flush_interval`
  (1 s; 0 = only `flush()`), `reconnect_delay` (1 s, doubling to 30 s), `connect_timeout`,
  `transport` (`Auto`, `WebSocket`, `Sse`), `connector`.
- `Auto` uses the WebSocket (`/api/sync/ws`) and switches to Server-Sent Events + POST for the rest
  of the session when the socket never reaches hello. Reconnects resume from `seq()`; 401, 402, 403
  and 404 are final (status `Closed`, `on_error` with the status in `code()`).
- `flush()` returns the server's push result JSON, `std::nullopt` when there was nothing to push,
  and throws `Error` when the push failed (the next flush retries it). Remote batches skip this
  client's own echoes; `seq()` advances once a batch is applied.
- Callbacks run on the client's two threads (stream, periodic push). `close()` (also the
  destructor) stops them; `attach(doc)` switches document (after `on_reload`).
- `SyncEngine` is the interface the client needs (`set_client_id`, `export_local_json`,
  `apply_json`); `DocumentSyncEngine` wraps a `Document`.

Networking is built in for `http://` / `ws://` over POSIX sockets (macOS, Linux, BSD): HTTP/1.1
(Content-Length and chunked bodies), SSE and an RFC 6455 client. For `https://` / `wss://` either
configure with `-DNEXPDF_SYNC_OPENSSL=ON` (defines `NEXPDF_SYNC_OPENSSL` and links OpenSSL: system
trust store, SNI, host name check) or set `Options::connector` to a function returning your own
`nexdevit::nexpdf::net::Connection` (read / write / shutdown over your TLS library or platform
sockets, e.g. Winsock or Schannel on Windows, where the built-in sockets are not available).
`nexdevit::nexpdf::net::post(url, content_type, body)` is a small HTTP client for other uses (the
tests use it for the TSA callback).

## Changes

- **1.1 (breaking):** string parameters the engine requires no longer have a default. (`fill_form_field(name, value)`, `set_annotation_contents`, `add_watermark`, `search_json`, `import_xfdf`, `attachment_data`, ...) Omitting one
  used to reach the engine as NULL and fail at run time with "X is NULL"; now it does not compile. Pass the
  value (an empty string is a value). Parameters with a meaning for "absent" (options JSON, passwords,
  `set_metadata` fields, the `add_bates` prefix, ...) keep their default. Which is which: `STRING_PARAMS`
  in `scripts/gen_sdks.py`.

## TLS thread safety

With `NEXPDF_SYNC_OPENSSL` the built-in connector keeps every use of an `SSL` object under one mutex
(OpenSSL does not allow two threads in one `SSL` at the same time, and the stream thread reads while
others write); the socket is non-blocking after the handshake and a call that has to wait does so in
`poll()` without the mutex, so a read waiting for data never blocks a push. Errors come from
`SSL_get_error`; reads time out after `Endpoint::read_timeout_ms` and writes after
`write_timeout_ms` (`SO_SNDTIMEO` on the plain TCP connector).

## Tests

```bash
cmake -S sdks/cpp -B build/cpp && cmake --build build/cpp && ctest --test-dir build/cpp
```

The licensed half runs when `NEXPDF_LICENSE` holds a key or license.xml path (platform
`$NEXPDF_PLATFORM`, default `server`; app id `$NEXPDF_APP_ID`, default `sdk-tests`).

`nexpdf_sync_test` (the sync client against a scripted server, stub engine) needs nothing else. The
TSA callback test runs when `NEXPDF_MOCK_PKI` is also set (`target/debug/examples/mock_pki_server`),
e.g. with the WebViewer trial key:

```bash
NEXPDF_LICENSE=licensing/webviewer-trial.key NEXPDF_APP_ID=nexpdf-webviewer \
NEXPDF_MOCK_PKI=target/debug/examples/mock_pki_server ctest --test-dir build/cpp
```

The client with the real engine against a running server: `scripts/sync-e2e.sh cpp`.
