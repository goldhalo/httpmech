# httpmech

English | [简体中文](README.md)

[![CI](https://github.com/goldhalo/httpmech/actions/workflows/ci.yml/badge.svg)](https://github.com/goldhalo/httpmech/actions/workflows/ci.yml)

**The server-side protocol layer for HTTP/1.1 and WebSocket**, built on top of [netmech](../netmech)'s TCP.
**In-process TLS is supported since v0.91** (HTTPS / WSS, `ServerConfig::tls` / `ClientConfig::tls`,
with ALPN pinned to `http/1.1`); if you'd rather not manage certificates yourself, nginx can still terminate TLS in front.
HTTP/2 / gRPC are **not in this library** (they live in the separate h2mech).
Static files are served by the optional `StaticFileHandler` component (chunked delivery, backpressure, files of any size;
see the "Static File Service" section); for extremely high-concurrency static serving, nginx is still recommended.

```
Mode A (in-process termination): browser ──HTTPS/WSS──► httpmech ──► netmech(TLS) ──► TCP
Mode B (nginx front end):       browser ──HTTPS/WSS──► nginx ──plaintext──► httpmech ──► netmech ──► TCP
```

- **Public headers do not depend on netmech**: when using only httpmech, you don't need to add netmech's headers to the include path
  (linking still requires `libnetmech.a`, see "Dependencies and License" below)
- Built-in routing, before/after hooks, WebSocket (handshake + frame layer), **zero external dependencies**
- C++17, no Boost / OpenSSL; the SHA-1 + Base64 used for the WebSocket handshake are also built in
- Unit + end-to-end tests; CI covers Linux (gcc/clang × Debug/Release) and Windows MSVC

---

## Scope

| Does | Doesn't do |
|---|---|
| HTTP/1.1 parsing and serialization, chunked request bodies | HTTP/2, gRPC (use h2mech) |
| **HTTPS / WSS (in-process TLS, v0.91, requires netmech built with `NETMECH_TLS=ON`)** | TLS 1.0/1.1, client certificate chain revocation (CRL/OCSP) |
| Routing (exact match) + before/after hooks | HTTP/2, gRPC |
| WebSocket (handshake, frame layer, fragmentation, ping/pong, close) | Application fibers / thread pools |
| keep-alive, streaming body, resource limits | Connection pooling / auto-reconnect / redirect following |
| `X-Real-IP` / `X-AGENT-SSL` proxy header detection (allowlist) | gzip, multipart |
| Static files + generic large-response channel (chunked delivery, backpressure, single/multi-range Range) | Directory listing, gzip, sendfile |
| **Client**: HttpClient (serial queue) / WebSocketClient | Connection pooling, auto-reconnect, cookie jar |

For design trade-offs, see **[docs/design.md](docs/design.md)** (including a comparison with wtoe::HttpProtocol).

---

## HTTPS / WSS (v0.91)

When netmech is built with `-DNETMECH_TLS=ON`, httpmech can terminate TLS directly:

```cpp
#include <netmech/tls.hpp>

// Server
auto tls = std::make_shared<netmech::TlsConfig>();
tls->cert_chain_file  = "server.crt";
tls->private_key_file = "server.key";
httpmech::ServerConfig cfg;
cfg.local = {"0.0.0.0", 443};
cfg.tls   = tls;                       // ← the only line you add
// ALPN is pinned by this library to {"http/1.1"} (this library does not speak h2)

// Client (pin the fingerprint for self-signed devices)
auto cli_tls = std::make_shared<netmech::TlsConfig>();
cli_tls->pinned_sha256 = "AB:CD:...";  // openssl x509 -fingerprint -sha256
httpmech::ClientConfig ccfg;
ccfg.remote = {"10.0.0.5", 443};
ccfg.tls    = cli_tls;

// WebSocket works the same way: WebSocketClientConfig::tls → wss://
```

Application code checks whether "this request is HTTPS" via `req.is_secure()` (the union of `is_secure_connection` and `X-Forwarded-Proto` / `X-AGENT-SSL` from trusted proxies).

---

## Complete Example

The snippet below is essentially the contents of `example/hello_server.cpp` and can be compiled and run directly:

```cpp
#include <httpmech/httpmech.hpp>
#include <chrono>
#include <cstdio>
#include <thread>

int main()
{
    auto router = std::make_shared<httpmech::Router>();

    // ---- Auth: returning false from before means a response was already sent; stop here ----
    router->before([](httpmech::HttpRequest& req, httpmech::ResponseWriter& out) {
        const auto token = req.header("Authorization");
        if (token.empty()) {
            out.end_status(httpmech::Status::unauthorized, "missing token");
            return false;
        }
        req.user = std::make_shared<std::string>(token);   // attach it for later use
        return true;
    });

    // ---- A GET ----
    router->get("/api/status", [](const httpmech::HttpRequest& req,
                                  httpmech::ResponseWriter& out) {
        out.set_content_type("application/json");
        out.write(std::string{R"({"ok":true,"path":")"} + std::string{req.path} + R"("})");
        out.end();
    });

    // ---- A POST: read the body and write it back ----
    router->post("/api/echo", [](const httpmech::HttpRequest& req,
                                 httpmech::ResponseWriter& out) {
        out.set_content_type("application/octet-stream");
        out.write(req.body);
        out.end();
    });

    // ---- WebSocket ----
    httpmech::WebSocketHandlers ws;
    ws.on_open = [](httpmech::WebSocketSession& s) { s.send_text("welcome"); };
    ws.on_message = [](httpmech::WebSocketSession& s,
                       httpmech::span<const std::uint8_t> data, bool is_text) {
        if (is_text) {
            s.send_text(std::string_view{reinterpret_cast<const char*>(data.data()), data.size()});
        } else {
            s.send_binary(data);
        }
    };
    ws.on_close = [](httpmech::WebSocketSession&, std::uint16_t code, std::string_view) {
        std::printf("ws closed: %u\n", code);
    };
    router->websocket("/ws/echo", std::move(ws));

    // ---- Access log: after receives the response summary ----
    router->after([](const httpmech::HttpRequest& req, const httpmech::ResponseSummary& res) {
        std::printf("%-6s %-16s -> %u  %zu B  %lld ms\n",
                    std::string{req.method_text}.c_str(), std::string{req.path}.c_str(),
                    res.status, res.body_bytes,
                    static_cast<long long>(res.elapsed.count()));
    });

    httpmech::ServerConfig cfg;
    cfg.local           = {"127.0.0.1", 8080};   // 0 works too; after start(), use local() to get the real port
    cfg.trusted_proxies = {"127.0.0.1"};         // trust nginx's X-Real-IP

    // No netmech needed: the server creates its own io runtime
    auto srv = httpmech::HttpServer::create(cfg, router);
    if (auto ec = srv->start()) {
        std::fprintf(stderr, "start 失败: %s\n", ec.message().c_str());
        return 1;
    }

    while (srv->running()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    srv->stop();
}
```

Running it:

```bash
cmake --build build --target hello_server
./build/bin/hello_server 8080

curl -i http://127.0.0.1:8080/api/status -H 'Authorization: x'
curl -i -X POST --data 'hello' http://127.0.0.1:8080/api/echo -H 'Authorization: x'
wscat -c ws://127.0.0.1:8080/ws/echo        # WebSocket echo
```

### Async Responses: Complete the Response on an Application Thread Pool

`on_request` callbacks run on the connection's io thread, so **do not block inside them**. When you need to query a database, write files, or wait on a downstream service, call `out.defer()` inside the callback to obtain an `AsyncResponse` handle, hand it to your application thread pool, and return immediately; after the worker computes the result, complete the response with `set_status/set_header/write/end` (`AsyncResponse` methods can be called from any thread; internally they post back to the connection's io thread to send):

```cpp
auto pool = std::make_shared<netmech::WorkerPool>();   // or your own thread pool

router->get("/api/report", [pool](const httpmech::HttpRequest& req,
                                  httpmech::ResponseWriter& out) {
    auto ar = out.defer();                 // take over this response; returns nullptr on failure
    if (!ar) { out.end_status(httpmech::Status::internal_error, "defer failed"); return; }
    const std::string path{req.path};
    pool->post([ar, path]() {
        const std::string body = build_report(path);   // slow work; does not occupy the io thread
        ar->set_content_type("application/json");
        ar->set_header("Cache-Control", "no-store");
        ar->write(body);
        ar->end();
    });
});
```

Semantics and boundaries:

- `defer()` may only be called inside `on_request()` / `on_body_end()`, and only once per request.
  After it is called, when the callback returns the library will not automatically send a response / synthesize a 500 / reset the connection, and it pauses reading the next request
  (pipelined requests are not dispatched early).
- Any status/header/body/provider set before `defer()` is carried over into the async handle; afterwards, all methods on the original
  `ResponseWriter` are ignored, and only the returned handle may be used.
- `AsyncResponse::end()` / `abort()` are idempotent; destroying the handle without calling `end/abort` automatically calls `abort()` (closes the connection).
- The time an async response may stay pending is bounded by `ServerConfig::async_timeout` (default 60s); on timeout or client disconnect,
  the connection is closed and a completion hook with `ok=false` fires once (`after` still receives the summary).
- It works with the existing async response-body channel: call `ar->set_body_provider(...)` and then `ar->end()`;
  large responses / streaming output are still driven chunk by chunk on the io thread, with backpressure.
- The `after` hook is driven by the "response actually completed" event, so under async responses `status/body_bytes/elapsed` are still accurate.
  Reading resumes after the response finishes or fails, and pipelined requests in the same buffer batch continue to be processed.

### HTTP Only, Without a Routing Table

`Router` is just a ready-made `RequestHandler` implementation. To handle all requests yourself, implement the interface directly and hand it to `HttpServer::create()`:

```cpp
class MyHandler : public httpmech::RequestHandler {
public:
    void on_request(httpmech::HttpRequest& req, httpmech::ResponseWriter& out) override
    {
        out.set_content_type("text/plain");
        out.write("hello");
        out.end();
    }
};

auto srv = httpmech::HttpServer::create(cfg, std::make_shared<MyHandler>());
```

### Large Bodies: Streaming Intake

The default is aggregate mode (the full body is delivered at once, within `max_body_bytes`). To accept uploads/large payloads, switch to streaming mode and the body is fed to you in chunks without occupying memory:

```cpp
httpmech::ServerConfig cfg;
cfg.body_mode = httpmech::Parser::BodyMode::stream;

class UploadHandler : public httpmech::RequestHandler {
public:
    void on_request(httpmech::HttpRequest&, httpmech::ResponseWriter&) override {}   // not called in streaming mode

    bool on_headers(httpmech::HttpRequest& req, httpmech::ResponseWriter& out) override
    {
        if (req.content_length().value_or(0) > 512ull * 1024 * 1024) {
            out.end_status(httpmech::Status::payload_too_large, "too big");
            return false;                       // reject early, save bandwidth
        }
        return true;
    }

    void on_body_data(httpmech::HttpRequest&, httpmech::span<const std::uint8_t> data) override
    {
        // Persist to disk / compute a digest / forward. data is only valid for the duration of this callback.
    }

    void on_body_end(httpmech::HttpRequest&, httpmech::ResponseWriter& out) override
    {
        out.end_status(httpmech::Status::ok, "stored");
    }
};
```

### Static File Service (Optional Component)

`StaticFileHandler` is a standalone `RequestHandler` that can either take over all requests or be mounted as the 404 fallback for the routing table. Files are delivered in chunks via `ResponseWriter::set_body_provider()`: the write-completion callback drives the next chunk, with at most 1 chunk (256 KiB) per connection in flight, so **memory usage is independent of file size**; slow clients are handled by `ServerConfig::max_send_queue_bytes` backpressure.

```cpp
httpmech::StaticFileConfig sf;
sf.root             = "./www";
sf.mount_point      = "/static";        // segment-boundary matching; won't swallow /statics/x
sf.mime_types["md"] = "text/markdown; charset=utf-8";
sf.extra_headers.set("Cache-Control", "public, max-age=60");
// sf.max_file_bytes defaults to 0 = unlimited; setting it to non-0 is just application policy (requests above it get 403)

httpmech::ServerConfig cfg;
cfg.max_send_queue_bytes = 2 * 1024 * 1024;   // optional: per-connection send queue high-water mark
// No need to tune max_buffered_response: it only governs the old write() path that auto-switches to chunked

auto router = std::make_shared<httpmech::Router>();
router->before(auth_hook);                    // auth runs before static files
auto files = httpmech::mount_static(router, std::move(sf));
if (!files->valid()) { /* files->error_message() */ }

auto srv = httpmech::HttpServer::create(cfg, router);
```

`mount_static()` registers `set_not_found()`, so `before` hooks (auth) still apply and are not skipped the way an cpp-httplib mount point skips pre-routing processing.

Supported: GET/HEAD, files of any size, `index.html`, directory 301, extension→MIME, `ETag`/`Last-Modified`, `If-None-Match`/`If-Modified-Since`/304, `If-Range`, single and multi-range `Range` (`multipart/byteranges`)/206/416 (including large offsets, DoS protection via a range-count limit), `Accept-Ranges`, 405 `Allow`, slow-client backpressure, keep-alive reuse.

Not supported: gzip / static compression (the zero-external-dependency rule; nginx can do it for you), directory listing, true sendfile / mmap zero-copy. Chunked delivery already reduces memory usage to be independent of file size, so adding platform-specific mapping code would yield limited benefit. The provider currently performs a synchronous `read()` of one chunk on the connection's io thread; if the root directory is on a slow network drive, integrators should move file IO to an application thread pool themselves and post it back via `Conn::post()`.

**Generic large-response capability**: `set_body_provider()` is not just for static files; large JSON and log streams can use it too (`include/httpmech/response_body.hpp`). The `after` hook is fired by the library when the response truly finishes, and under async responses `ResponseSummary`'s `body_bytes` / `elapsed` are still accurate.

Path safety follows cpp-httplib's approach: percent-decode first, then reject `..`/empty segments/trailing dots and spaces/NUL/backslash (on Windows `:` is also rejected, to block NTFS streams such as `a.txt::$DATA`), and finally prefix-compare the `weakly_canonical()` path against the canonicalized root to block symlink/junction escapes.

Running the example:

```bash
cmake --build build --target static_server
./build/bin/static_server 8080 ./www

curl -i  http://127.0.0.1:8080/
curl -I  http://127.0.0.1:8080/index.html
curl -i -H 'Range: bytes=0-9' http://127.0.0.1:8080/index.html
curl -i -H 'If-None-Match: <ETag>' http://127.0.0.1:8080/index.html
```

### JSON-Configured Static Server

`static_json_server` accepts a single argument: the path to a JSON configuration file. The listening port and all static file service settings are read from JSON (vendored `thirdparty/nlohmann`, MIT 3.11.3, no extra dependencies).

```bash
cmake --build build --target static_json_server
./build/bin/static_json_server example/static_server.json
```

See `example/static_server.json` for all fields; the structure is as follows:

```json
{
  "server": { "host": "0.0.0.0", "port": 8080, "max_send_queue_bytes": 2097152 },
  "static": {
    "root": "./www",
    "mount_point": "/",
    "index_file": "index.html",
    "enable_range": true,
    "enable_etag": true,
    "mime_types": { "md": "text/markdown; charset=utf-8" },
    "headers": { "Cache-Control": "public, max-age=60" }
  }
}
```

| JSON field | Corresponding API | Default |
|---|---|---|
| `server.host` / `port` | `ServerConfig::local` | `0.0.0.0:8080` (port 0 = system-assigned; the actual port is printed after startup) |
| `server.server_name` / `emit_date` | Same-named members | `httpmech-static` / `true` |
| `server.max_send_queue_bytes` | Same-named member | 2 MiB |
| `static.root` / `mount_point` / `index_file` | Same-named `StaticFileConfig` members | `./www` / `/` / `index.html` |
| `static.default_content_type` / `max_file_bytes` | Same-named members | `application/octet-stream` / 0 (unlimited) |
| `static.enable_range` / `enable_etag` / `redirect_directory` | Same-named members | `true` |
| `static.mime_types` / `headers` | Same-named maps, overridden entry by entry | empty |

Missing fields fall back to defaults; a wrong type or an unopenable file prints `config error: ...` and exits with a non-zero code.
Keys in `mime_types` are case-insensitive and may include a leading `.`.

### Client

```cpp
// ---- HTTP ----
httpmech::ClientConfig ccfg;
ccfg.remote = {"192.168.3.10", 9898};

auto cli = httpmech::HttpClient::create(ccfg);

class MyHandler : public httpmech::ResponseHandler {
public:
    void on_response(const httpmech::HttpResponse& resp) override
    {
        // resp.body is complete in aggregate mode; the view is only valid inside the callback
        std::printf("status=%u body=%zu\n", resp.status_code, resp.body.size());
    }
    void on_complete(std::error_code ec) override
    {
        if (ec) { std::fprintf(stderr, "%s\n", ec.message().c_str()); }
    }
};

httpmech::RequestSpec spec;
spec.method = httpmech::Method::post;
spec.target = "/api/v1/report";
spec.headers.set("Content-Type", "application/json");
spec.body   = R"({"dev":"m1","p":123.4})";
cli->request(std::move(spec), std::make_shared<MyHandler>());   // serial queue
```

```cpp
// ---- WebSocket ----
httpmech::WebSocketClientConfig wcfg;
wcfg.remote = {"192.168.3.10", 8080};
wcfg.path   = "/ws/events";

auto ws = httpmech::WebSocketClient::create(wcfg);

httpmech::WebSocketClientHandlers h;
h.on_open    = [](httpmech::WebSocketSession& s) { s.send_text("hi"); };
h.on_message = [](httpmech::WebSocketSession&, httpmech::span<const std::uint8_t> d, bool) {
    // One complete message received (unmasked, fragments reassembled)
};
h.on_close   = [](httpmech::WebSocketSession&, std::uint16_t code, std::string_view) {};
h.on_error   = [](std::error_code ec) { std::fprintf(stderr, "%s\n", ec.message().c_str()); };

ws->connect(std::move(h));      // async: results arrive via callbacks
```

Two conventions for the client:

- **One connection + a serial queue**, not a connection pool. Only one request is in flight at a time; the rest are queued;
  for concurrency, create multiple `HttpClient` instances.
- **No automatic reconnect**. After a disconnect, `on_close` / `on_error` each fire once; the backoff strategy is up to the application.
- HTTP `4xx/5xx` are handed to the application (via `status_code` in `on_response`) and are **not** treated as
  `ec`; `ec` only means "no response was obtained" (cannot connect, timeout, protocol error).

### Client

```cpp
// ---- HTTP ----
httpmech::ClientConfig ccfg;
ccfg.remote = {"192.168.3.10", 9898};

auto cli = httpmech::HttpClient::create(ccfg);

class MyHandler : public httpmech::ResponseHandler {
public:
    void on_response(const httpmech::HttpResponse& resp) override
    {
        // resp.body is complete in aggregate mode; the view is only valid inside the callback
        std::printf("status=%u body=%zu
", resp.status_code, resp.body.size());
    }
    void on_complete(std::error_code ec) override
    {
        if (ec) { std::fprintf(stderr, "%s
", ec.message().c_str()); }
    }
};

httpmech::RequestSpec spec;
spec.method = httpmech::Method::post;
spec.target = "/api/v1/report";
spec.headers.set("Content-Type", "application/json");
spec.body   = R"({"dev":"m1","p":123.4})";
cli->request(std::move(spec), std::make_shared<MyHandler>());   // serial queue
```

```cpp
// ---- WebSocket ----
httpmech::WebSocketClientConfig wcfg;
wcfg.remote = {"192.168.3.10", 8080};
wcfg.path   = "/ws/events";

auto ws = httpmech::WebSocketClient::create(wcfg);

httpmech::WebSocketClientHandlers h;
h.on_open    = [](httpmech::WebSocketSession& s) { s.send_text("hi"); };
h.on_message = [](httpmech::WebSocketSession&, httpmech::span<const std::uint8_t> d, bool) {
    // One complete message received (unmasked, fragments reassembled)
};
h.on_close   = [](httpmech::WebSocketSession&, std::uint16_t code, std::string_view) {};
h.on_error   = [](std::error_code ec) { std::fprintf(stderr, "%s
", ec.message().c_str()); };

ws->connect(std::move(h));      // async: results arrive via callbacks
```

Two conventions for the client:

- **One connection + a serial queue**, not a connection pool. Only one request is in flight at a time; the rest are queued;
  for concurrency, create multiple `HttpClient` instances.
- **No automatic reconnect**. After a disconnect, `on_close` / `on_error` each fire once; the backoff strategy is up to the application.
- HTTP `4xx/5xx` are handed to the application (via `status_code` in `on_response`) and are **not** treated as
  `ec`; `ec` only means "no response was obtained" (cannot connect, timeout, protocol error).

---

## Contracts (Four Rules to Remember)

1. **Views are borrowed**: the `string_view` / `span` in `HttpRequest` / `HttpResponse` point into the parser buffer and **become invalid as soon as the callback returns**. If you need to keep them beyond the callback, copy them yourself.
2. **Callbacks are serial**: callbacks for the same connection run serially on that connection's io thread, never concurrently;
   different connections may run concurrently, so lock shared state yourself. Don't block in callbacks — hand long-running work to your own thread pool
   (this library **does not provide** fibers or application-level thread scheduling).
3. **You must finish the response**: once in a handler you must finish with `out.end()` or `out.upgrade_websocket()`;
   otherwise the library appends a `500` and disconnects.
4. **`req.user` belongs to the application**: the library never reads or interprets it; `before` → routing → `after`
   pass the same `HttpRequest`, so this slot carries through.

---

## ⚠️ The Underlying `Mechanism` Must Disable `linger_zero`

`netmech::Mechanism::Config::linger_zero = true` sets the socket's `SO_LINGER` to `{1, 0}`: **`close()` sends an RST immediately, discarding data that has not yet entered the kernel**.

HTTP's `Connection: close` is precisely "write the response and close right away", so the last packet gets dropped —
the client never receives the response, the server gets no error signal either, and only packet capture reveals it.

- netmech's default is `false` (normal four-way handshake, data guaranteed to be delivered) — **simply keep the default**.
- httpmech checks this in `start()`: if it finds `linger_zero == true`, it directly returns
  `Errc::linger_zero_enabled`, and the error message explains how to fix it.
- If Modbus in some process really needs `linger_zero = true`, give it **its own `Mechanism`**; if HTTP truly must share one, set
  `ServerConfig::allow_linger_zero` to true and accept the risk of dropped responses yourself.

The end-to-end test `connection close` specifically verifies this: an 8 KiB response is delivered intact and terminated with FIN
(`recv() == 0`), not RST.

---

## Building

```bash
# Put netmech in a sibling directory (../netmech), or use -DHTTPMECH_NETMECH_DIR=<path>
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure     # or run ./build/bin/httpmech_ut directly
```

Cross-compiling for aarch64:

```bash
cmake -S . -B build-aarch64 \
      -DCMAKE_TOOLCHAIN_FILE=../netmech/cmake/aarch64-linux-gnu.cmake \
      -DCMAKE_BUILD_TYPE=Release
```

## Installing and Using in Other Projects

```bash
cmake --install ../netmech/build      # install the dependency first (by family convention this repo installs only itself)
cmake --install build                 # default prefix: Linux /usr/local, Windows C:/Program Files/httpmech
```

```cmake
find_package(httpmech REQUIRED)
target_link_libraries(app PRIVATE httpmech::httpmech)
```

Installed layout:

```
<prefix>/include/httpmech/*.hpp                      # only this library's headers
<prefix>/lib/libhttpmech.a                           # picohttpparser is compiled in
<prefix>/lib/cmake/httpmech/httpmech{Config,ConfigVersion,Targets}.cmake
<prefix>/share/doc/httpmech/LICENSE
<prefix>/share/doc/httpmech/LICENSE.picohttpparser   # notice required by the MIT license
```

**picohttpparser is no longer shipped as a separate library**: it is compiled into `libhttpmech.a` (its symbols carry the `httpmech_`
prefix, so even if rtspmech embeds its own copy there will be no link-time collisions). Consumers only need to link a single `.a`.

---

## Directory Structure

```
httpmech/
├── include/httpmech/      Public headers
│   ├── httpmech.hpp       Umbrella header
│   ├── common.hpp         Method / Status / Limits / Errc
│   ├── endpoint.hpp       Endpoint (IP + port, does not include netmech)
│   ├── span.hpp           Read-only span
│   ├── headers.hpp        HeadersView (borrowed) / Headers (owning)
│   ├── message.hpp        HttpRequest / HttpResponse + proxy header detection
│   ├── parser.hpp         Incremental HTTP parser
│   ├── websocket.hpp      WebSocket server (session / config / handshake)
│   ├── server.hpp         HttpServer / ResponseWriter / RequestHandler
│   ├── response_body.hpp  DataSink / ContentProvider (async large responses)
│   ├── router.hpp         Router: exact routing + before/after
│   ├── static_file.hpp    StaticFileHandler (optional static file component)
│   └── client.hpp         HttpClient / WebSocketClient
├── src/                   Implementation (parser / server / router / static_file / websocket / sha1+base64)
├── test/                  Unit tests + end-to-end tests
├── example/               hello_server / static_server / static_json_server + JSON config example
├── docs/design.md         High-level design
└── thirdparty/            picohttpparser, nlohmann/json (both MIT, vendored)
```

## Dependencies and License

- Transport: [netmech](https://github.com/goldhalo/netmech) (bundles Asio, no Boost installation required)
  - **No dependency at the header level**: none of `include/httpmech/*.hpp` contains `#include <netmech/...>`;
    only `create_with_mechanism()` forward-declares `netmech::Mechanism`.
    So projects that "only want httpmech" don't need to provide netmech's headers.
  - **Required at the link level**: `libhttpmech.a` calls netmech internally, so you must ultimately link `libnetmech.a`
    (`find_package(httpmech)` pulls it in automatically).
  - When running multiple libraries in one process (for example httpmech + modbusmech) and you want them to share one io thread pool:
    first call `netmech::initialize(n)` once, or pass the same `Mechanism` to each library's `create_with_mechanism()`.
    If you don't, each library creates its own (the thread pool is still shared process-wide; only each `Mechanism`
    manages its own listeners).
- Parsing: [picohttpparser](https://github.com/h2o/picohttpparser) (MIT, vendored)
- JSON configuration for examples: [nlohmann/json](https://github.com/nlohmann/json) 3.11.3
  (MIT, vendored under `thirdparty/nlohmann/`; used only by `example/static_json_server.cpp`,
  **not installed with the library**, and does not affect `libhttpmech`'s dependency surface)
- This library: MIT, see [LICENSE](LICENSE)

## Shared Library and Runtime Injection

```bash
cmake -S . -B build-shared -DHTTPMECH_LIBRARY_TYPE=SHARED
```

- The public API is exported via `HTTPMECH_API` (Windows `dllexport/dllimport`; Linux hidden visibility
  + `-Wl,--exclude-libs,ALL`);
- A SHARED build also builds netmech as a shared library (`libnetmech.so` / `netmech.dll`):
  both sides must be on the same io runtime, otherwise Runtime injection would be used across copies. When shipping, distribute both
  shared libraries together and retain netmech's MIT license notice.

```cpp
#include <netmech/runtime.hpp>

netmech::Runtime::Options o;
o.io_threads = 2;
auto rt = netmech::Runtime::create(o);

httpmech::ServerConfig cfg;
cfg.local   = {"0.0.0.0", 8080};
cfg.runtime = rt;                    // ServerConfig / ClientConfig / WebSocketClientConfig

auto srv = httpmech::HttpServer::create(cfg, handler);
```

When `runtime` is not passed, behavior is the same as before (the process-wide default runtime).
