# NexPDF for C++ (`nexpdf.hpp`)

> This repository holds the open-source (MIT) bindings of **NexPDF**, a commercial PDF SDK.
> The NexPDF engine it calls is proprietary and distributed separately as binaries; viewing works
> without a key, and every other feature needs a NexPDF license key. The engine for each release is
> attached to this repository's [Releases](../../releases). Synced from the NexPDF source tree at
> commit `9ac53e8`.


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

## Tests

```bash
cmake -S sdks/cpp -B build/cpp && cmake --build build/cpp && ctest --test-dir build/cpp
```

The licensed half runs when `NEXPDF_LICENSE` holds a key or license.xml path (platform
`$NEXPDF_PLATFORM`, default `server`; app id `$NEXPDF_APP_ID`, default `sdk-tests`).
