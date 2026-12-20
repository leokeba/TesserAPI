# Fuzz harnesses

libFuzzer harnesses, under ASan and UBSan, for what a remote client controls:

| Harness | Input | Checks |
|---|---|---|
| `fuzz_json` | first byte: nesting limit (low 6 bits) and the upload filter (bit 6); the rest: text for `tesser::parseJson` | what parses serializes back (`JsonWriter::variant`) to JSON that parses |
| `fuzz_request` | lines fed to two `LineTransport` clients of `wildcard_cases::Fixture` (lists, keyed lists, arrays, actions, a `User`-only node), one trusted, one with a token check (`{"op":"auth"}`) | every line written back is JSON |
| `fuzz_transfer` | lines fed to a `LineTransport` on `file_cases::Fixture` (upload with size limit and extension, download, text file); the whole input also to the base64 decoder | every line written back is JSON; `base64Decode` and `crc32OfBase64` agree; decode/encode round trip |
| `fuzz_http` | a query value, a Host and an Origin, separated by NUL bytes, for `tesser/http_checks.h` | `urlDecode`'s length; `contentDisposition` gives one quoted ASCII name; `*` and the server's own origin are allowed |
| `fuzz_http_query` | the query string itself, for `parseQueryOptions` (`tesser/query_options.cpp`), through its splitter (`queryLookup`) | depth stays within its limit; the Query's views say what the text holds; a hint that stayed is not one of the booleans `events` takes; the same query parses the same way twice |
| `fuzz_http_transfer` | HTTP file transfers as `HttpServer` drives them (docs/DESIGN.md section 10.2): records of uploads and downloads over the fixture's file nodes -- an upload's body announced (Content-Length) and written in the plan's pieces (slow, cut short, over the announced size, the client gone mid-body, the sink failing), a download read in pieces of its own size, takeovers of the path | every reply written is JSON; `expected()`/`received()`/`active()` and the API's claim agree with the calls that ran; a download of what an upload left gives it back byte for byte |
| `fuzz_udp` | a sequence of records: datagrams from four fake addresses, the clock moving between them, session restarts, side datagrams sent, for `UdpLink::packet()`/`tick()`/`sendSide()` (headers, fragments, the duplicate windows, advertisements, the side channel) | every datagram sent has a well-formed header; every message reassembled from sent fragments is JSON; one reliable set, then the same datagram again, is delivered exactly once; side datagrams reach `onSide()` with the arrival time, and `sendSide()` goes out with the session's nonce |

The HTTP query parser itself is ESP-IDF's (`httpd_query_key_value`): `fuzz_http_query` drives the decisions TesserAPI makes of a query (`src/tesser/query_options.cpp`) through a host copy of the splitter; what TesserAPI does with a query value after it (percent-decoding, `?filename=`) is in `fuzz_http`, and what an envelope's query members do is in `fuzz_request`.

## Running

clang with libFuzzer is needed (any clang ≥ 14; the official LLVM release tarball works without installing). The lock-order checks (`TESSER_LOCK_CHECK`) stay on unless `NDEBUG` is set.

```sh
cmake -S . -B build-fuzz -DTESSER_FUZZ=ON -DTESSER_BUILD_TESTS=OFF \
      -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_CXX_FLAGS=-O1
cmake --build build-fuzz -j
python3 test/fuzz/seeds.py build-fuzz/seeds          # seeds from the host tests' string literals
mkdir -p build-fuzz/corpus/request
build-fuzz/test/fuzz/fuzz_request -max_len=4096 -max_total_time=1200 \
      build-fuzz/corpus/request build-fuzz/seeds/request
```

A crash leaves `crash-<sha1>` in the current directory; `build-fuzz/test/fuzz/fuzz_request crash-<sha1>` replays it. Each crash found becomes a host test case beside the code it concerns, with its fix.

CI (`.github/workflows/ci.yml`, job `fuzz-smoke`) builds these on every push and runs each harness for 60 s on the seeds: a harness that stops building, or a shallow crash, fails the push.

Nightly, `.github/workflows/fuzz-nightly.yml` runs each harness for 45 minutes (`-max_total_time=2700`) on the corpus its previous night left in its artifact.
Before the run, the previous corpus and the seeds are merged (`-merge=1` into an empty directory keeps an input only while it covers a coverage feature no input before it covers); the run writes an input for every new coverage feature it finds, and before the upload the corpus is merged once more the same way.
Measured on `fuzz_json`: a 30-minute night wrote 10459 files and 5.9 MB, and the merge kept 928 files and 250 KB with the same 736 edges; the pruned corpus is what goes back into the artifact, whatever the run found.
The corpus therefore persists and grows across days with the features the fuzzer adds (826 files and 731 edges after a minute of fuzzing, 928 and 736 after a 30-minute night) instead of with every near-duplicate it writes along the way.
A crash — found by a run, or an input a merge skips because it crashes the target — fails its harness's job and keeps the input in an artifact named by run number, to be reduced to a host test case as above; the other harnesses keep running.
