// =============================================================================
//  httpmech 单元测试（自带的极简断言框架，不引第三方）
// =============================================================================
#include <httpmech/httpmech.hpp>

#include <netmech/runtime.hpp>

// 只有 linger_zero 那个用例需要直接构造 netmech 的 Mechanism
#include <netmech/mechanism.hpp>

#include <netmech/tls.hpp>

// HTTPS 用例在运行时生成自签证书（仅 NETMECH_TLS=ON 的构建）。
#if defined(NETMECH_HAS_TLS)
#    include <openssl/evp.h>
#    include <openssl/pem.h>
#    include <openssl/x509.h>
#endif

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <atomic>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <vector>
#include <string_view>
#include <mutex>
#include <cstddef>
#include <cstdint>
#include <system_error>
#include <utility>

#if defined(_WIN32)
#    include <windows.h>
#else
#    include <arpa/inet.h>
#    include <netinet/in.h>
#    include <sys/socket.h>
#    include <unistd.h>
#endif


namespace {

int g_checks = 0;
int g_fails  = 0;
const char* g_case = "";

#define CHECK(expr)                                                              \
    do {                                                                         \
        ++g_checks;                                                              \
        if (!(expr)) {                                                           \
            ++g_fails;                                                           \
            std::printf("    FAIL [%s] %s:%d  %s\n", g_case, __FILE__, __LINE__, \
                        #expr);                                                  \
        }                                                                        \
    } while (0)

#define CHECK_EQ(a, b)                                                           \
    do {                                                                         \
        ++g_checks;                                                              \
        if (!((a) == (b))) {                                                     \
            ++g_fails;                                                           \
            std::printf("    FAIL [%s] %s:%d  %s != %s\n", g_case, __FILE__,      \
                        __LINE__, #a, #b);                                       \
        }                                                                        \
    } while (0)

/// 条件为假时记录失败并**直接返回**（后续代码不可执行时用）
#define REQUIRE(expr)                                                            \
    do {                                                                         \
        ++g_checks;                                                              \
        if (!(expr)) {                                                           \
            ++g_fails;                                                           \
            std::printf("    FAIL [%s] %s:%d  REQUIRE %s\n", g_case, __FILE__,    \
                        __LINE__, #expr);                                        \
            return;                                                              \
        }                                                                        \
    } while (0)

using httpmech::span;

std::string to_str(span<const std::uint8_t> s)
{
    return std::string{reinterpret_cast<const char*>(s.data()), s.size()};
}

span<const std::uint8_t> bytes(const std::string& s)
{
    return span<const std::uint8_t>{reinterpret_cast<const std::uint8_t*>(s.data()), s.size()};
}

/// 把整段数据一次喂完，返回事件序列（聚合模式应当一次给出 message）。
struct FeedOnce {
    httpmech::Parser::Result result;
    std::error_code          ec;
    std::string              path;
    std::string              body;
    std::size_t              header_count = 0;
};

FeedOnce feed_all(httpmech::Parser& p, const std::string& data)
{
    FeedOnce out{};
    out.result = p.feed(bytes(data), out.ec);
    out.path   = std::string{p.request().path};
    out.body = to_str(p.request().body);
    out.header_count = p.request().headers.size();
    return out;
}

// =============================================================================
//  用例
// =============================================================================

void test_simple_get()
{
    g_case = "simple GET";
    httpmech::Parser p{httpmech::Parser::Role::server};
    auto r = feed_all(p, "GET /api/v1/status?x=1 HTTP/1.1\r\nHost: a\r\n\r\n");

    CHECK(r.result == httpmech::Parser::Result::message);
    CHECK(!r.ec);
    CHECK_EQ(p.request().method, httpmech::Method::get);
    CHECK_EQ(r.path, std::string{"/api/v1/status"});
    CHECK_EQ(std::string{p.request().query}, std::string{"x=1"});
    CHECK_EQ(std::string{p.request().host()}, std::string{"a"});
    CHECK_EQ(r.header_count, std::size_t{1});
    CHECK(p.request().body.empty());
    CHECK(p.request().keep_alive);
    CHECK_EQ(p.messages(), std::uint64_t{1});
}

void test_content_length_body()
{
    g_case = "POST with Content-Length";
    httpmech::Parser p{httpmech::Parser::Role::server};
    auto r = feed_all(p,
                      "POST /cfg HTTP/1.1\r\nHost: a\r\nContent-Length: 11\r\n"
                      "Content-Type: application/json; charset=utf-8\r\n\r\n"
                      "{\"a\":12345}");

    CHECK(r.result == httpmech::Parser::Result::message);
    CHECK_EQ(r.body, std::string{"{\"a\":12345}"});
    CHECK_EQ(std::string{p.request().content_type()}, std::string{"application/json"});
    CHECK(p.request().content_length().has_value());
    CHECK_EQ(*p.request().content_length(), std::uint64_t{11});
}

void test_chunked_body()
{
    g_case = "chunked body";
    httpmech::Parser p{httpmech::Parser::Role::server};
    auto r = feed_all(p,
                      "POST /up HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: chunked\r\n\r\n"
                      "4\r\nWiki\r\n5\r\npedia\r\n0\r\n\r\n");

    CHECK(r.result == httpmech::Parser::Result::message);
    CHECK_EQ(r.body, std::string{"Wikipedia"});
    CHECK(p.request().is_chunked());
}

void test_split_feed()
{
    g_case = "1 byte at a time";
    const std::string wire =
        "POST /x HTTP/1.1\r\nHost: a\r\nContent-Length: 5\r\n\r\nhello";

    httpmech::Parser p{httpmech::Parser::Role::server};
    std::error_code ec;
    httpmech::Parser::Result last = httpmech::Parser::Result::need_more;

    for (char c : wire) {
        const std::uint8_t b = static_cast<std::uint8_t>(c);
        last = p.feed(span<const std::uint8_t>{&b, 1}, ec);
        CHECK(!ec);
    }
    CHECK(last == httpmech::Parser::Result::message);
    CHECK_EQ(to_str(p.request().body), std::string{"hello"});
}

void test_pipelining()
{
    g_case = "two requests in one buffer";
    httpmech::Parser p{httpmech::Parser::Role::server};
    std::error_code ec;

    auto r = p.feed(bytes("GET /a HTTP/1.1\r\nHost: h\r\n\r\n"
                          "GET /b HTTP/1.1\r\nHost: h\r\n\r\n"),
                    ec);
    CHECK(r == httpmech::Parser::Result::message);
    CHECK(!ec);
    CHECK_EQ(std::string{p.request().path}, std::string{"/a"});

    p.reset();
    CHECK(p.pending() > 0);

    r = p.next(ec);
    CHECK(r == httpmech::Parser::Result::message);
    CHECK_EQ(std::string{p.request().path}, std::string{"/b"});
    CHECK_EQ(p.messages(), std::uint64_t{2});
}

void test_stream_mode()
{
    g_case = "stream body events";
    httpmech::Parser::Config cfg;
    cfg.body_mode = httpmech::Parser::BodyMode::stream;

    httpmech::Parser p{httpmech::Parser::Role::server, cfg};
    std::error_code ec;

    auto r = p.feed(bytes("POST /x HTTP/1.1\r\nHost: a\r\nContent-Length: 10\r\n\r\n"
                          "0123456789"),
                    ec);
    CHECK(r == httpmech::Parser::Result::headers);
    CHECK(p.request().body_streamed == false);   // 该字段由 server 层填，解析器不管

    std::string got;
    for (;;) {
        r = p.next(ec);
        if (r == httpmech::Parser::Result::body_chunk) {
            CHECK_EQ(p.body_chunk().size(), std::size_t{10});
            got.append(to_str(p.body_chunk()));
            continue;
        }
        CHECK(r == httpmech::Parser::Result::message_end);
        break;
    }
    CHECK_EQ(got, std::string{"0123456789"});
}

void test_keep_alive_semantics()
{
    g_case = "keep-alive flags";
    {
        httpmech::Parser p{httpmech::Parser::Role::server};
        feed_all(p, "GET / HTTP/1.1\r\nHost: a\r\nConnection: close\r\n\r\n");
        CHECK(!p.request().keep_alive);
    }
    {
        httpmech::Parser p{httpmech::Parser::Role::server};
        feed_all(p, "GET / HTTP/1.0\r\nHost: a\r\n\r\n");
        CHECK(!p.request().keep_alive);
    }
    {
        httpmech::Parser p{httpmech::Parser::Role::server};
        feed_all(p, "GET / HTTP/1.0\r\nHost: a\r\nConnection: keep-alive\r\n\r\n");
        CHECK(p.request().keep_alive);
    }
}

void test_limits()
{
    g_case = "header too large";
    {
        httpmech::Parser::Config cfg;
        cfg.limits.max_header_bytes = 32;
        httpmech::Parser p{httpmech::Parser::Role::server, cfg};
        std::error_code ec;
        p.feed(bytes("GET / HTTP/1.1\r\nHost: aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\r\n\r\n"), ec);
        CHECK_EQ(ec, httpmech::make_error_code(httpmech::Errc::header_too_large));
    }
    g_case = "body too large";
    {
        httpmech::Parser::Config cfg;
        cfg.limits.max_body_bytes = 4;
        httpmech::Parser p{httpmech::Parser::Role::server, cfg};
        std::error_code ec;
        p.feed(bytes("POST / HTTP/1.1\r\nHost: a\r\nContent-Length: 10\r\n\r\n0123456789"), ec);
        CHECK_EQ(ec, httpmech::make_error_code(httpmech::Errc::body_too_large));
    }
    g_case = "CL + TE conflict";
    {
        httpmech::Parser p{httpmech::Parser::Role::server};
        std::error_code ec;
        p.feed(bytes("POST / HTTP/1.1\r\nHost: a\r\nContent-Length: 3\r\n"
                     "Transfer-Encoding: chunked\r\n\r\n0\r\n\r\n"),
               ec);
        CHECK_EQ(ec, httpmech::make_error_code(httpmech::Errc::conflicting_length));
    }
    g_case = "bad request line";
    {
        httpmech::Parser p{httpmech::Parser::Role::server};
        std::error_code ec;
        p.feed(bytes("GARBAGE\r\n\r\n"), ec);
        CHECK(ec);
    }
}

void test_proxy_headers()
{
    g_case = "proxy headers";
    httpmech::Parser p{httpmech::Parser::Role::server};
    feed_all(p,
             "GET / HTTP/1.1\r\nHost: a\r\nX-Real-IP: 10.1.2.3\r\nX-Real-PORT: 5555\r\n"
             "X-AGENT-SSL: 1\r\n\r\n");

    // 未标记为可信代理时一律不采信
    CHECK(p.request().real_ip().empty());
    CHECK_EQ(p.request().real_port(), std::uint16_t{0});
    CHECK(!p.request().is_forwarded_https());
}

void test_headers_container()
{
    g_case = "Headers (owning)";
    httpmech::Headers h;
    h.set("Content-Type", "text/plain");
    h.add("Set-Cookie", "a=1");
    h.add("Set-Cookie", "b=2");
    CHECK_EQ(h.count("set-cookie"), std::size_t{2});
    CHECK_EQ(std::string{h.get("CONTENT-TYPE")}, std::string{"text/plain"});

    auto v = h.view();
    CHECK_EQ(v.size(), std::size_t{3});
    CHECK_EQ(std::string{v.get("SET-COOKIE")}, std::string{"a=1"});

    h.set("Set-Cookie", "c=3");   // set 覆盖同名
    CHECK_EQ(h.count("Set-Cookie"), std::size_t{1});
    CHECK_EQ(h.size(), std::size_t{2});
}

void test_websocket_accept()
{
    g_case = "websocket accept";
    // RFC 6455 §1.3 的官方例子
    CHECK_EQ(httpmech::make_websocket_accept("dGhlIHNhbXBsZSBub25jZQ=="),
             std::string{"s3pPLMBiTxaQ9kYGzzhZRbK+xOo="});
}

void test_status()
{
    g_case = "status helpers";
    CHECK_EQ(std::string{httpmech::reason_phrase(httpmech::Status::not_found)},
             std::string{"Not Found"});
    CHECK(httpmech::status_from(404) == httpmech::Status::not_found);
    CHECK(httpmech::status_from(999) == httpmech::Status::other);
    CHECK(httpmech::is_server_error(httpmech::Status::bad_gateway));
    CHECK(!httpmech::is_success(httpmech::Status::not_found));
    CHECK_EQ(std::string{httpmech::to_string(httpmech::Method::delete_)}, std::string{"DELETE"});
    CHECK(httpmech::method_from("PATCH") == httpmech::Method::patch);
}

// =============================================================================
//  端到端：起一个真服务端，用阻塞 socket 发真请求
// =============================================================================
// =============================================================================
//  Parser：Content-Length / Transfer-Encoding 的三态校验
//
//  以前非法 CL、冲突 CL、TE 非 chunked 全都被当成「没有 body」静默放行，
//  剩余字节会被当成下一条请求（请求走私面，RFC 9112 §6.3 要求 400）。
// =============================================================================
void test_parser_length_validation()
{
    g_case = "invalid content-length";
    {
        httpmech::Parser p{httpmech::Parser::Role::server};
        std::error_code ec;
        p.feed(bytes("POST / HTTP/1.1\r\nHost: a\r\nContent-Length: abc\r\n\r\n"), ec);
        CHECK_EQ(ec, httpmech::make_error_code(httpmech::Errc::bad_content_length));
    }
    g_case = "conflicting content-length";
    {
        httpmech::Parser p{httpmech::Parser::Role::server};
        std::error_code ec;
        p.feed(bytes("POST / HTTP/1.1\r\nHost: a\r\nContent-Length: 5\r\n"
                     "Content-Length: 10\r\n\r\nhellohello"),
               ec);
        CHECK_EQ(ec, httpmech::make_error_code(httpmech::Errc::bad_content_length));
    }
    g_case = "duplicate identical content-length";
    {
        httpmech::Parser p{httpmech::Parser::Role::server};
        std::error_code ec;
        p.feed(bytes("POST / HTTP/1.1\r\nHost: a\r\nContent-Length: 5\r\n"
                     "Content-Length: 5\r\n\r\nhello"),
               ec);
        CHECK(!ec);
        CHECK_EQ(p.messages(), std::uint64_t{1});
        CHECK_EQ(p.request().body.size(), std::size_t{5});
    }
    g_case = "transfer-encoding without final chunked";
    {
        httpmech::Parser p{httpmech::Parser::Role::server};
        std::error_code ec;
        p.feed(bytes("POST / HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: gzip\r\n\r\n"), ec);
        CHECK_EQ(ec, httpmech::make_error_code(httpmech::Errc::unsupported_transfer_coding));
    }
    g_case = "transfer-encoding across fields";
    {
        httpmech::Parser p{httpmech::Parser::Role::server};
        std::error_code ec;
        p.feed(bytes("POST / HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: gzip\r\n"
                     "Transfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n0\r\n\r\n"),
               ec);
        CHECK(!ec);
        CHECK_EQ(p.messages(), std::uint64_t{1});
        CHECK_EQ(p.request().body.size(), std::size_t{5});
    }
    g_case = "small header limit with body in same feed";
    {
        // 头部上限按「头块」算，不能把同一批 read 里的 body 也算进去
        httpmech::Parser::Config cfg;
        cfg.limits.max_header_bytes = 64;
        httpmech::Parser p{httpmech::Parser::Role::server, cfg};
        std::error_code ec;
        const std::string wire =
            "POST / HTTP/1.1\r\nHost: a\r\nContent-Length: 100\r\n\r\n" +
            std::string(100, 'x');
        p.feed(bytes(wire), ec);
        CHECK(!ec);
        CHECK_EQ(p.messages(), std::uint64_t{1});
        CHECK_EQ(p.request().body.size(), std::size_t{100});
    }
}

// =============================================================================
//  静态文件：纯逻辑用例（跨平台，Windows 也跑）
// =============================================================================
void test_static_file_utils()
{
    g_case = "static file utils";
    using namespace httpmech;

    // --- 路径校验 ---
    CHECK(is_safe_url_path("/"));
    CHECK(is_safe_url_path("/a/b.txt"));
    CHECK(is_safe_url_path("/dir/"));
    CHECK(!is_safe_url_path(""));
    CHECK(!is_safe_url_path("a/b"));
    CHECK(!is_safe_url_path("/../secret"));
    CHECK(!is_safe_url_path("/a/../b"));
    CHECK(!is_safe_url_path("/a//b"));
    CHECK(!is_safe_url_path("/a\\b"));
    CHECK(!is_safe_url_path("/a/ "));
    CHECK(!is_safe_url_path("/a."));
    {
        std::string with_nul{"/a"};
        with_nul.push_back('\0');
        with_nul += "b";
        CHECK(!is_safe_url_path(with_nul));
    }

    // --- percent 解码 + 解码后再校验 ---
    std::string out;
    CHECK(percent_decode_path("/a%20b/%2e%2e/c", out));
    CHECK_EQ(out, std::string{"/a b/../c"});
    CHECK(!is_safe_url_path(out));
    CHECK(percent_decode_path("/%41.txt", out));
    CHECK_EQ(out, std::string{"/A.txt"});
    CHECK(is_safe_url_path(out));
    CHECK(!percent_decode_path("/a%", out));
    CHECK(!percent_decode_path("/a%0", out));
    CHECK(!percent_decode_path("/a%G1", out));

    // --- MIME ---
    CHECK_EQ(std::string{mime_type_for_extension("txt")}, std::string{"text/plain"});
    CHECK_EQ(std::string{mime_type_for_extension(".TXT")}, std::string{"text/plain"});
    CHECK_EQ(std::string{mime_type_for_extension("JPG")}, std::string{"image/jpeg"});
    CHECK(mime_type_for_extension("no_such_ext").empty());

    // --- 416 枚举与标准短语 ---
    CHECK(status_from(416) == Status::range_not_satisfiable);
    CHECK_EQ(std::string{reason_phrase(Status::range_not_satisfiable)},
             std::string{"Range Not Satisfiable"});

    // --- 配置校验 ---
    StaticFileConfig bad;
    bad.root = "";
    StaticFileHandler h0{bad};
    CHECK(!h0.valid());
    CHECK(!h0.error_message().empty());

    StaticFileConfig bad2;
    bad2.mount_point = "static";
    bad2.root = ".";
    StaticFileHandler h1{bad2};
    CHECK(!h1.valid());

    StaticFileConfig ok;
    ok.root = ".";
    StaticFileHandler h2{ok};
    CHECK(h2.valid());
    CHECK(!h2.resolved_root().empty());
    CHECK_EQ(h2.config().index_file, std::string{"index.html"});
    CHECK(mount_static(nullptr, std::move(ok))->valid());
}

#if !defined(_WIN32)

int tcp_connect(const char* ip, std::uint16_t port)
{
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port   = htons(port);
    ::inet_pton(AF_INET, ip, &addr.sin_addr);

    timeval tv{};
    tv.tv_sec = 3;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

std::string tcp_roundtrip(int fd, const std::string& req)
{
    if (::send(fd, req.data(), req.size(), 0) < 0) {
        return {};
    }
    std::string resp;
    char        buf[4096];
    for (;;) {
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) {
            break;
        }
        resp.append(buf, static_cast<std::size_t>(n));
        // 简单判据：收到 Content-Length 指定的字节数就停
        const auto hdr_end = resp.find("\r\n\r\n");
        if (hdr_end != std::string::npos) {
            const auto cl_pos = resp.find("Content-Length: ");
            if (cl_pos != std::string::npos && cl_pos < hdr_end) {
                const std::size_t cl = std::strtoul(resp.c_str() + cl_pos + 16, nullptr, 10);
                if (resp.size() >= hdr_end + 4 + cl) {
                    break;
                }
            } else {
                break;
            }
        }
    }
    return resp;
}

// --- WebSocket 用的原始收发 ---

bool tcp_send_all(int fd, const std::string& data)
{
    std::size_t sent = 0;
    while (sent < data.size()) {
        const ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, 0);
        if (n <= 0) {
            return false;
        }
        sent += static_cast<std::size_t>(n);
    }
    return true;
}

bool tcp_recv_exact(int fd, char* out, std::size_t n)
{
    std::size_t got = 0;
    while (got < n) {
        const ssize_t r = ::recv(fd, out + got, n - got, 0);
        if (r <= 0) {
            return false;
        }
        got += static_cast<std::size_t>(r);
    }
    return true;
}

/// 构造一帧（客户端 → 服务端必须打掩码）
std::string ws_build_frame(std::uint8_t opcode, const std::string& payload, bool fin = true)
{
    std::string f;
    f.push_back(static_cast<char>((fin ? 0x80 : 0x00) | opcode));

    const std::uint8_t mask_bit = 0x80;
    if (payload.size() < 126) {
        f.push_back(static_cast<char>(mask_bit | payload.size()));
    } else {
        f.push_back(static_cast<char>(mask_bit | 126));
        f.push_back(static_cast<char>((payload.size() >> 8) & 0xFF));
        f.push_back(static_cast<char>(payload.size() & 0xFF));
    }
    const std::uint8_t key[4] = {0x37, 0xFA, 0x21, 0x3D};
    f.append(reinterpret_cast<const char*>(key), 4);
    for (std::size_t i = 0; i < payload.size(); ++i) {
        f.push_back(static_cast<char>(static_cast<std::uint8_t>(payload[i]) ^ key[i % 4]));
    }
    return f;
}

/// 读一帧；失败返回 false
bool ws_read_frame(int fd, std::uint8_t& opcode, std::string& payload)
{
    unsigned char hdr[2];
    if (!tcp_recv_exact(fd, reinterpret_cast<char*>(hdr), 2)) {
        return false;
    }
    opcode = static_cast<std::uint8_t>(hdr[0] & 0x0F);
    const bool masked = (hdr[1] & 0x80) != 0;
    std::uint64_t len = hdr[1] & 0x7F;
    if (len == 126) {
        unsigned char ext[2];
        if (!tcp_recv_exact(fd, reinterpret_cast<char*>(ext), 2)) {
            return false;
        }
        len = (static_cast<std::uint64_t>(ext[0]) << 8) | ext[1];
    } else if (len == 127) {
        unsigned char ext[8];
        if (!tcp_recv_exact(fd, reinterpret_cast<char*>(ext), 8)) {
            return false;
        }
        len = 0;
        for (int i = 0; i < 8; ++i) {
            len = (len << 8) | ext[i];
        }
    }
    unsigned char key[4] = {0, 0, 0, 0};
    if (masked && !tcp_recv_exact(fd, reinterpret_cast<char*>(key), 4)) {
        return false;
    }
    payload.assign(static_cast<std::size_t>(len), '\0');
    if (len != 0 && !tcp_recv_exact(fd, &payload[0], static_cast<std::size_t>(len))) {
        return false;
    }
    if (masked) {
        for (std::size_t i = 0; i < payload.size(); ++i) {
            payload[i] = static_cast<char>(static_cast<std::uint8_t>(payload[i]) ^ key[i % 4]);
        }
    }
    return true;
}

// =============================================================================
//  Connection: close —— 应答必须完整送达，且以 FIN 收尾（不能是 RST）
// =============================================================================
void test_connection_close_delivery()
{
    g_case = "connection close delivery";

    httpmech::ServerConfig cfg;
    cfg.local     = {"127.0.0.1", 0};
    cfg.emit_date = false;

    auto router = std::make_shared<httpmech::Router>();

    // 8 KiB 的 body：足够大到需要分多次 write，逼近内核缓冲区边界
    const std::string payload(8 * 1024, 'z');
    router->get("/big", [payload](const httpmech::HttpRequest&,
                                  httpmech::ResponseWriter& out) {
        out.set_content_type("text/plain");
        out.write(payload);
        out.end();
    });

    auto srv  = httpmech::HttpServer::create(cfg, router);
    REQUIRE(srv != nullptr);
    REQUIRE(!srv->start());

    const int fd = tcp_connect("127.0.0.1", srv->local().port());
    REQUIRE(fd >= 0);

    REQUIRE(tcp_send_all(fd,
        "GET /big HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n"));

    // 一直读到 EOF
    std::string resp;
    char        buf[4096];
    bool        clean_eof = false;
    for (;;) {
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n > 0) {
            resp.append(buf, static_cast<std::size_t>(n));
            continue;
        }
        // n == 0 → 正常 FIN；n < 0 → 超时或 RST
        clean_eof = (n == 0);
        break;
    }

    CHECK(clean_eof);   // 如果是 RST，这里会是 false（ECONNRESET）
    CHECK(resp.find("HTTP/1.1 200 OK") != std::string::npos);
    CHECK(resp.find("Connection: close") != std::string::npos);
    // 正文必须一个字节都不少
    CHECK(resp.size() >= payload.size());
    CHECK(resp.compare(resp.size() - payload.size(), payload.size(), payload) == 0);

    ::close(fd);
    srv->stop();
}

// =============================================================================
//  linger_zero 拦截：SO_LINGER{1,0} 会丢最后那一包，必须在启动时拦住
// =============================================================================
void test_linger_zero_guard()
{
    g_case = "linger_zero guard";

    auto router = std::make_shared<httpmech::Router>();
    router->get("/", [](const httpmech::HttpRequest&, httpmech::ResponseWriter& out) {
        out.end_status(httpmech::Status::ok, "ok");
    });

    // 用 linger_zero = true 建 Mechanism：HTTP 会拒绝启动
    netmech::Mechanism::Config mcfg;
    mcfg.linger_zero = true;
    auto mech_bad    = netmech::Mechanism::create(mcfg);

    httpmech::ServerConfig cfg;
    cfg.local = {"127.0.0.1", 0};

    auto srv = httpmech::HttpServer::create_with_mechanism(mech_bad, cfg, router);
    REQUIRE(srv != nullptr);
    const auto ec = srv->start();
    CHECK(ec == httpmech::make_error_code(httpmech::Errc::linger_zero_enabled));
    CHECK(!srv->running());

    // 显式放开后允许启动（自己承担丢应答的风险）
    httpmech::ServerConfig cfg2 = cfg;
    cfg2.allow_linger_zero      = true;
    auto srv2 = httpmech::HttpServer::create_with_mechanism(mech_bad, cfg2, router);
    REQUIRE(srv2 != nullptr);
    CHECK(!srv2->start());
    srv2->stop();
}

// =============================================================================
//  客户端
// =============================================================================

/// 同步等待帮手：回调在 io 线程，测试线程在这里等。
struct Waiter {
    std::mutex              mu;
    std::condition_variable cv;
    bool                    done = false;

    void signal()
    {
        std::lock_guard<std::mutex> lk(mu);
        done = true;
        cv.notify_all();
    }
    bool wait(int ms = 5000)
    {
        std::unique_lock<std::mutex> lk(mu);
        return cv.wait_for(lk, std::chrono::milliseconds(ms), [this] { return done; });
    }
};

/// 只收整条的处理器
class SyncHandler : public httpmech::ResponseHandler {
public:
    explicit SyncHandler(std::shared_ptr<Waiter> w) : waiter(std::move(w)) {}

    void on_response(const httpmech::HttpResponse& resp) override
    {
        status = resp.status_code;
        body.assign(reinterpret_cast<const char*>(resp.body.data()), resp.body.size());
    }
    void on_complete(std::error_code e) override
    {
        ec = e;
        waiter->signal();
    }

    std::shared_ptr<Waiter> waiter;
    std::string             body;
    std::uint16_t           status = 0;
    std::error_code         ec;
};

void test_http_client_e2e()
{
    g_case = "http client e2e";

    // --- 起一个真服务端 ---
    httpmech::ServerConfig cfg;
    cfg.local     = {"127.0.0.1", 0};
    cfg.emit_date = false;

    auto router = std::make_shared<httpmech::Router>();
    router->get("/api/status", [](const httpmech::HttpRequest&,
                                  httpmech::ResponseWriter& out) {
        out.set_content_type("application/json");
        out.write(R"({"ok":true})");
        out.end();
    });
    router->post("/api/echo", [](const httpmech::HttpRequest& req,
                                 httpmech::ResponseWriter& out) {
        out.write(req.body);
        out.end();
    });

    auto srv = httpmech::HttpServer::create(cfg, router);
    REQUIRE(srv != nullptr);
    REQUIRE(!srv->start());

    // --- 客户端连过去 ---
    httpmech::ClientConfig ccfg;
    ccfg.remote = {"127.0.0.1", srv->local().port()};
    auto cli    = httpmech::HttpClient::create(ccfg);
    REQUIRE(cli != nullptr);

    // 1) GET
    {
        auto w = std::make_shared<Waiter>();
        auto h = std::make_shared<SyncHandler>(w);
        httpmech::RequestSpec spec;
        spec.target = "/api/status";
        REQUIRE(cli->request(std::move(spec), h));
        CHECK(w->wait());
        CHECK(!h->ec);
        CHECK_EQ(static_cast<int>(h->status), 200);
        CHECK_EQ(h->body, std::string{R"({"ok":true})"});
    }

    // 2) POST（同一条连接复用）
    {
        auto w = std::make_shared<Waiter>();
        auto h = std::make_shared<SyncHandler>(w);
        httpmech::RequestSpec spec;
        spec.method = httpmech::Method::post;
        spec.target = "/api/echo";
        spec.body   = "hello-client";
        REQUIRE(cli->request(std::move(spec), h));
        CHECK(w->wait());
        CHECK(!h->ec);
        CHECK_EQ(h->body, std::string{"hello-client"});
    }

    // 3) 404 也要原样交给应用（不当作错误）
    {
        auto w = std::make_shared<Waiter>();
        auto h = std::make_shared<SyncHandler>(w);
        httpmech::RequestSpec spec;
        spec.target = "/nope";
        REQUIRE(cli->request(std::move(spec), h));
        CHECK(w->wait());
        CHECK(!h->ec);
        CHECK_EQ(static_cast<int>(h->status), 404);
    }

    CHECK(cli->requests_total() >= 3);
    CHECK_EQ(cli->failures_total(), std::uint64_t{0});

    cli->close();
    srv->stop();
}

// -----------------------------------------------------------------------------
//  HTTPS / wss（v0.91，仅 NETMECH_TLS=ON 的构建）
//
//  证书在运行时用 OpenSSL C API 生成（EC P-256 自签），不往仓库塞 PEM。
// -----------------------------------------------------------------------------
#if defined(NETMECH_HAS_TLS)

namespace {

struct TestCert {
    std::string cert_path;
    std::string key_path;
    std::string fingerprint;   ///< 小写 hex，无分隔符
    bool        ok = false;

    TestCert() = default;
    TestCert(const TestCert&) = delete;
    TestCert& operator=(const TestCert&) = delete;

    /// 移动构造：把临时文件的所有权转移过去（源对象清空，析构时不再删文件）。
    ///
    /// 不能省：`TestCert cert = make_self_signed();` 返回的是具名局部对象，
    /// NRVO 不保证；没有移动构造时 GCC/Clang 会报 "use of deleted function"
    /// （MSVC happen to 能过 —— 正是 CI 上 Linux 才会暴露的那类差异）。
    TestCert(TestCert&& other) noexcept
        : cert_path(std::move(other.cert_path))
        , key_path(std::move(other.key_path))
        , fingerprint(std::move(other.fingerprint))
        , ok(other.ok)
    {
        other.cert_path.clear();
        other.key_path.clear();
        other.ok = false;
    }

    ~TestCert()
    {
        if (!cert_path.empty()) std::remove(cert_path.c_str());
        if (!key_path.empty()) std::remove(key_path.c_str());
    }

    std::string wrong_fingerprint() const
    {
        std::string bad = fingerprint;
        if (!bad.empty()) bad.back() = (bad.back() == 'f') ? '0' : 'f';
        return bad;
    }
};

std::string temp_path(const char* suffix)
{
    static std::atomic<unsigned> seq{0};
    const auto dir  = std::filesystem::temp_directory_path();
    const auto name = std::string("httpmech_tls_") + std::to_string(seq.fetch_add(1)) + suffix;
    return (dir / name).string();
}

/// 生成自签证书（EC P-256）。写 PEM 一律用 BIO_*：Windows 上把 FILE* 交给
/// 独立 DLL 的 OpenSSL 会 abort（OPENSSL_Uplink: no OPENSSL_Applink）。
TestCert make_self_signed()
{
    TestCert out;

    EVP_PKEY_CTX* pctx = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr);
    if (pctx == nullptr) return out;
    EVP_PKEY* pkey = nullptr;
    bool ok = (EVP_PKEY_keygen_init(pctx) == 1);
    ok = ok && (EVP_PKEY_CTX_set_ec_paramgen_curve_nid(pctx, NID_X9_62_prime256v1) == 1);
    ok = ok && (EVP_PKEY_keygen(pctx, &pkey) == 1);
    EVP_PKEY_CTX_free(pctx);
    if (!ok || pkey == nullptr) {
        if (pkey != nullptr) EVP_PKEY_free(pkey);
        return out;
    }

    X509* x = X509_new();
    if (x == nullptr) {
        EVP_PKEY_free(pkey);
        return out;
    }

    bool cert_ok = (X509_set_version(x, 2) == 1);
    if (cert_ok) {
        ASN1_INTEGER* serial = ASN1_INTEGER_new();
        cert_ok = (serial != nullptr) && (ASN1_INTEGER_set(serial, 1) == 1)
                  && (X509_set_serialNumber(x, serial) == 1);
        if (serial != nullptr) ASN1_INTEGER_free(serial);
    }
    if (cert_ok) {
        ASN1_TIME* nb = ASN1_TIME_new();
        ASN1_TIME* na = ASN1_TIME_new();
        const std::time_t now = std::time(nullptr);
        cert_ok = (nb != nullptr) && (na != nullptr)
                  && (ASN1_TIME_set(nb, now - 60) != nullptr)
                  && (ASN1_TIME_set(na, now + 3600) != nullptr)
                  && (X509_set1_notBefore(x, nb) == 1)
                  && (X509_set1_notAfter(x, na) == 1);
        if (nb != nullptr) ASN1_TIME_free(nb);
        if (na != nullptr) ASN1_TIME_free(na);
    }
    if (cert_ok) {
        X509_NAME* name = X509_NAME_new();
        cert_ok = (name != nullptr)
                  && (X509_NAME_add_entry_by_txt(
                          name, "CN", MBSTRING_ASC,
                          reinterpret_cast<const unsigned char*>("httpmech-test"),
                          -1, -1, 0) == 1)
                  && (X509_set_subject_name(x, name) == 1)
                  && (X509_set_issuer_name(x, name) == 1);
        if (name != nullptr) X509_NAME_free(name);
    }
    cert_ok = cert_ok && (X509_set_pubkey(x, pkey) == 1);
    cert_ok = cert_ok && (X509_sign(x, pkey, EVP_sha256()) > 0);

    if (cert_ok) {
        unsigned char digest[EVP_MAX_MD_SIZE];
        unsigned int  len = 0;
        cert_ok = (X509_digest(x, EVP_sha256(), digest, &len) == 1);
        if (cert_ok) {
            static const char kHex[] = "0123456789abcdef";
            out.fingerprint.reserve(static_cast<std::size_t>(len) * 2);
            for (unsigned int i = 0; i < len; ++i) {
                out.fingerprint.push_back(kHex[(digest[i] >> 4) & 0x0F]);
                out.fingerprint.push_back(kHex[digest[i] & 0x0F]);
            }
        }
    }

    if (cert_ok) {
        out.cert_path = temp_path(".crt.pem");
        out.key_path  = temp_path(".key.pem");

        BIO* bc = BIO_new_file(out.cert_path.c_str(), "wb");
        cert_ok = (bc != nullptr);
        if (bc != nullptr) {
            cert_ok = (PEM_write_bio_X509(bc, x) == 1);
            BIO_free(bc);
        }
        BIO* bk = BIO_new_file(out.key_path.c_str(), "wb");
        if (bk == nullptr) {
            cert_ok = false;
        } else {
            cert_ok = cert_ok
                      && (PEM_write_bio_PrivateKey(bk, pkey, nullptr, nullptr, 0, nullptr,
                                                   nullptr) == 1);
            BIO_free(bk);
        }
    }

    X509_free(x);
    EVP_PKEY_free(pkey);
    out.ok = cert_ok;
    return out;
}

} // namespace

void test_https_e2e()
{
    g_case = "https e2e";

    TestCert cert = make_self_signed();
    REQUIRE(cert.ok);

    auto srv_tls = std::make_shared<netmech::TlsConfig>();
    srv_tls->cert_chain_file  = cert.cert_path;
    srv_tls->private_key_file = cert.key_path;

    httpmech::ServerConfig cfg;
    cfg.local     = {"127.0.0.1", 0};
    cfg.emit_date = false;
    cfg.tls       = srv_tls;

    // 服务端把 is_secure() 记下来：这条断言才是"进程内 TLS 真的生效"的证据。
    auto saw_secure = std::make_shared<std::atomic<bool>>(false);
    auto router     = std::make_shared<httpmech::Router>();
    router->post("/api/echo", [saw_secure](const httpmech::HttpRequest& req,
                                           httpmech::ResponseWriter& out) {
        saw_secure->store(req.is_secure());
        out.write(req.body);
        out.end();
    });

    auto srv = httpmech::HttpServer::create(cfg, router);
    REQUIRE(srv != nullptr);
    REQUIRE(!srv->start());

    // --- 正确指纹：必须成功，且服务端看到 is_secure() == true ---
    {
        auto cli_tls            = std::make_shared<netmech::TlsConfig>();
        cli_tls->pinned_sha256  = cert.fingerprint;
        cli_tls->server_name    = "httpmech-test";

        httpmech::ClientConfig ccfg;
        ccfg.remote = {"127.0.0.1", srv->local().port()};
        ccfg.tls    = cli_tls;

        auto cli = httpmech::HttpClient::create(ccfg);
        REQUIRE(cli != nullptr);

        auto w = std::make_shared<Waiter>();
        auto h = std::make_shared<SyncHandler>(w);
        httpmech::RequestSpec spec;
        spec.method = httpmech::Method::post;
        spec.target = "/api/echo";
        spec.body   = "hello-https";
        REQUIRE(cli->request(std::move(spec), h));
        CHECK(w->wait());
        CHECK(!h->ec);
        CHECK_EQ(static_cast<int>(h->status), 200);
        CHECK_EQ(h->body, std::string{"hello-https"});
        CHECK(saw_secure->load());
        CHECK_EQ(cli->failures_total(), std::uint64_t{0});
        cli->close();
    }

    // --- 指纹不对：握手必须失败（HTTP 层拿不到响应） ---
    {
        auto bad_tls           = std::make_shared<netmech::TlsConfig>();
        bad_tls->pinned_sha256 = cert.wrong_fingerprint();

        httpmech::ClientConfig ccfg;
        ccfg.remote = {"127.0.0.1", srv->local().port()};
        ccfg.tls    = bad_tls;

        auto cli = httpmech::HttpClient::create(ccfg);
        REQUIRE(cli != nullptr);

        auto w = std::make_shared<Waiter>();
        auto h = std::make_shared<SyncHandler>(w);
        httpmech::RequestSpec spec;
        spec.target = "/api/echo";
        REQUIRE(cli->request(std::move(spec), h));
        CHECK(w->wait());
        CHECK(static_cast<bool>(h->ec));
        cli->close();
    }

    srv->stop();
}

#else  // NETMECH_HAS_TLS

void test_https_e2e()
{
    g_case = "https e2e";
    // 本构建没编 TLS：只验证"配了 tls 会在受理阶段被明确拒绝"这一条语义。
    auto tls = std::make_shared<netmech::TlsConfig>();
    tls->cert_chain_file  = "nope.crt";
    tls->private_key_file = "nope.key";

    httpmech::ServerConfig cfg;
    cfg.local = {"127.0.0.1", 0};
    cfg.tls   = tls;

    auto router = std::make_shared<httpmech::Router>();
    auto srv    = httpmech::HttpServer::create(cfg, router);
    REQUIRE(srv != nullptr);
    const std::error_code ec = srv->start();
    CHECK(static_cast<bool>(ec));   // 未编 TLS → tls_unsupported
}

#endif // NETMECH_HAS_TLS

// -----------------------------------------------------------------------------
//  chunked 响应：用一个"假服务端"直接往 socket 里写手写报文。
//  我们自己的服务端只会发 Content-Length，chunked 解码路径只能这样测。
// -----------------------------------------------------------------------------
void test_http_client_chunked()
{
    g_case = "http client chunked";

    const int lfd = ::socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(lfd >= 0);
    int one = 1;
    ::setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    sockaddr_in addr{};
    addr.sin_family      = AF_INET;
    addr.sin_port        = htons(0);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(::bind(lfd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    REQUIRE(::listen(lfd, 4) == 0);

    socklen_t alen = sizeof(addr);
    REQUIRE(::getsockname(lfd, reinterpret_cast<sockaddr*>(&addr), &alen) == 0);
    const std::uint16_t port = ntohs(addr.sin_port);

    std::thread fake([lfd] {
        const int c = ::accept(lfd, nullptr, nullptr);
        if (c < 0) {
            return;
        }
        char buf[1024];
        (void)::recv(c, buf, sizeof(buf), 0);   // 请求内容不关心
        const std::string resp =
            "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
            "4\r\nWiki\r\n5\r\npedia\r\n0\r\n\r\n";
        (void)::send(c, resp.data(), resp.size(), 0);
        ::shutdown(c, SHUT_WR);
        ::close(c);
    });

    httpmech::ClientConfig ccfg;
    ccfg.remote = {"127.0.0.1", port};
    auto cli    = httpmech::HttpClient::create(ccfg);
    REQUIRE(cli != nullptr);

    auto w = std::make_shared<Waiter>();
    auto h = std::make_shared<SyncHandler>(w);
    httpmech::RequestSpec spec;
    spec.target = "/x";
    REQUIRE(cli->request(std::move(spec), h));
    CHECK(w->wait());
    CHECK(!h->ec);
    CHECK_EQ(static_cast<int>(h->status), 200);
    CHECK_EQ(h->body, std::string{"Wikipedia"});

    cli->close();
    fake.join();
    ::close(lfd);
}

void test_websocket_client_e2e()
{
    g_case = "websocket client e2e";

    // 服务端：/ws 回显
    httpmech::ServerConfig cfg;
    cfg.local     = {"127.0.0.1", 0};
    cfg.emit_date = false;

    auto router = std::make_shared<httpmech::Router>();
    httpmech::WebSocketHandlers ws;
    ws.on_open = [](httpmech::WebSocketSession& s) { s.send_text("server-hello"); };
    ws.on_message = [](httpmech::WebSocketSession& s,
                       httpmech::span<const std::uint8_t> d, bool text) {
        if (text) {
            s.send_text(std::string_view{reinterpret_cast<const char*>(d.data()), d.size()});
        } else {
            s.send_binary(d);
        }
    };
    router->websocket("/ws", std::move(ws));

    auto srv = httpmech::HttpServer::create(cfg, router);
    REQUIRE(srv != nullptr);
    REQUIRE(!srv->start());

    // 客户端
    httpmech::WebSocketClientConfig wcfg;
    wcfg.remote = {"127.0.0.1", srv->local().port()};
    wcfg.path   = "/ws";
    auto cli    = httpmech::WebSocketClient::create(wcfg);
    REQUIRE(cli != nullptr);

    auto wait_open  = std::make_shared<Waiter>();
    auto wait_first = std::make_shared<Waiter>();
    auto wait_echo  = std::make_shared<Waiter>();
    std::string first_msg;
    std::string echo_msg;
    std::error_code conn_ec;

    httpmech::WebSocketClientHandlers h;
    // 按值捕获 Waiter：回调可能在测试函数返回后仍在 io 线程上跑，
    // 按引用捕获会让 Waiter 先析构（TSan 报过 cond_destroy 竞争）。
    h.on_open = [&, wait_open](httpmech::WebSocketSession& s) {
        wait_open->signal();
        s.send_text("client-hi");
    };
    h.on_message = [&, wait_first, wait_echo](httpmech::WebSocketSession&,
                                              httpmech::span<const std::uint8_t> d,
                                              bool /*text*/) {
        const std::string m{reinterpret_cast<const char*>(d.data()), d.size()};
        if (!wait_first->done) {
            first_msg = m;
            wait_first->signal();
        } else {
            echo_msg = m;
            wait_echo->signal();
        }
    };
    h.on_close = [](httpmech::WebSocketSession&, std::uint16_t, std::string_view) {};
    h.on_error = [&, wait_open](std::error_code ec) {
        conn_ec = ec;
        wait_open->signal();
    };

    REQUIRE(cli->connect(std::move(h)));
    CHECK(wait_open->wait());
    CHECK(!conn_ec);
    CHECK(cli->is_open());

    CHECK(wait_first->wait());
    CHECK_EQ(first_msg, std::string{"server-hello"});

    CHECK(wait_echo->wait());
    CHECK_EQ(echo_msg, std::string{"client-hi"});

    CHECK_EQ(cli->messages_received(), std::uint64_t{2});

    cli->close();
    srv->stop();
    // 等 io 线程把在途回调跑完，再让 Waiter 析构
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
}

// ---------------------------------------------------------------------------
// WS 的**超时终止**路径必须回调 on_close（恰好一次）
//
// 这条以前是零覆盖，而它正是 🔴 的病灶：tick 的两个超时分支只置
// `state=closed` + 关传输，随后的 on_transport_closed 一看状态已经是 closed
// 就直接 return —— **一次都不回调**，应用靠 on_close 清理的每连接状态全残留。
//
// 做法：idle_timeout 调到 300ms（默认 120s），握手后什么都不发，等 sweeper
// 把这条件收掉。
// ---------------------------------------------------------------------------
void test_websocket_idle_timeout_calls_on_close()
{
    g_case = "websocket idle timeout on_close";

    httpmech::ServerConfig cfg;
    cfg.local                    = {"127.0.0.1", 0};
    cfg.emit_date                = false;
    cfg.server_name              = "httpmech-ut";
    cfg.websocket.idle_timeout   = std::chrono::milliseconds(300);   // 仅测试
    cfg.websocket.ping_interval  = std::chrono::milliseconds(0);     // 别让 ping 续命

    std::atomic<int> closed{0};
    std::atomic<int> opened{0};

    auto router = std::make_shared<httpmech::Router>();

    httpmech::WebSocketHandlers ws;
    ws.on_open = [&opened](httpmech::WebSocketSession&) { opened.fetch_add(1); };
    ws.on_close = [&closed](httpmech::WebSocketSession&, std::uint16_t,
                            std::string_view) { closed.fetch_add(1); };
    router->websocket("/ws", std::move(ws));

    auto srv = httpmech::HttpServer::create(cfg, router);
    REQUIRE(srv != nullptr);
    REQUIRE(!srv->start());
    const std::uint16_t port = srv->local().port();
    REQUIRE(port != 0);

    const int fd = tcp_connect("127.0.0.1", port);
    REQUIRE(fd >= 0);

    const std::string key = "dGhlIHNhbXBsZSBub25jZQ==";
    const std::string req =
        "GET /ws HTTP/1.1\r\nHost: t\r\nUpgrade: websocket\r\n"
        "Connection: Upgrade\r\nSec-WebSocket-Key: " + key + "\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n";
    REQUIRE(tcp_send_all(fd, req));

    std::string head;
    char        c = 0;
    while (head.find("\r\n\r\n") == std::string::npos) {
        if (!tcp_recv_exact(fd, &c, 1)) {
            break;
        }
        head.push_back(c);
    }
    CHECK(head.rfind("HTTP/1.1 101", 0) == 0);

    // 握手之后**一个字节都不发**：等 idle 超时（sweeper 每秒跳一次）
    for (int i = 0; i < 100 && closed.load() == 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    CHECK_EQ(opened.load(), 1);
    if (closed.load() != 1) {
        std::printf("    !! WS idle 超时的 on_close 调用次数 = %d（契约是恰好一次，"
                    "修之前是 0 次）\n",
                    closed.load());
    }
    CHECK_EQ(closed.load(), 1);

    // 再等一会儿，确认不会补第二次
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    CHECK_EQ(closed.load(), 1);

    ::close(fd);
    srv->stop();
}

void test_websocket_e2e()
{
    g_case = "websocket e2e";

    httpmech::ServerConfig cfg;
    cfg.local       = {"127.0.0.1", 0};
    cfg.emit_date   = false;
    cfg.server_name = "httpmech-ut";

    auto router = std::make_shared<httpmech::Router>();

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
    router->websocket("/ws", std::move(ws));

    auto srv  = httpmech::HttpServer::create(cfg, router);
    REQUIRE(srv != nullptr);
    REQUIRE(!srv->start());
    const std::uint16_t port = srv->local().port();
    REQUIRE(port != 0);

    const int fd = tcp_connect("127.0.0.1", port);
    REQUIRE(fd >= 0);

    // --- 握手 ---
    const std::string key = "dGhlIHNhbXBsZSBub25jZQ==";
    const std::string req =
        "GET /ws HTTP/1.1\r\nHost: t\r\nUpgrade: websocket\r\n"
        "Connection: Upgrade\r\nSec-WebSocket-Key: " + key + "\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n";
    REQUIRE(tcp_send_all(fd, req));

    std::string head;
    char        c = 0;
    while (head.find("\r\n\r\n") == std::string::npos) {
        if (!tcp_recv_exact(fd, &c, 1)) {
            break;
        }
        head.push_back(c);
    }
    CHECK(head.rfind("HTTP/1.1 101", 0) == 0);
    // RFC 6455 §1.3 的例子：这个 key 对应的 accept 是固定值
    CHECK(head.find("s3pPLMBiTxaQ9kYGzzhZRbK+xOo=") != std::string::npos);

    // --- on_open 主动发的欢迎消息 ---
    {
        std::uint8_t op = 0;
        std::string  payload;
        REQUIRE(ws_read_frame(fd, op, payload));
        CHECK_EQ(static_cast<int>(op), 0x1);
        CHECK_EQ(payload, std::string{"welcome"});
    }

    // --- 文本回显 ---
    REQUIRE(tcp_send_all(fd, ws_build_frame(0x1, "ping-text")));
    {
        std::uint8_t op = 0;
        std::string  payload;
        REQUIRE(ws_read_frame(fd, op, payload));
        CHECK_EQ(static_cast<int>(op), 0x1);
        CHECK_EQ(payload, std::string{"ping-text"});
    }

    // --- 二进制回显（含 126~65535 的长度前缀）---
    {
        std::string big(300, 'x');
        REQUIRE(tcp_send_all(fd, ws_build_frame(0x2, big)));
        std::uint8_t op = 0;
        std::string  payload;
        REQUIRE(ws_read_frame(fd, op, payload));
        CHECK_EQ(static_cast<int>(op), 0x2);
        CHECK_EQ(payload.size(), big.size());
    }

    // --- ping 自动回 pong ---
    REQUIRE(tcp_send_all(fd, ws_build_frame(0x9, "hb")));
    {
        std::uint8_t op = 0;
        std::string  payload;
        REQUIRE(ws_read_frame(fd, op, payload));
        CHECK_EQ(static_cast<int>(op), 0xA);
        CHECK_EQ(payload, std::string{"hb"});
    }

    // --- 分片：两段拼成一条消息 ---
    {
        REQUIRE(tcp_send_all(fd, ws_build_frame(0x1, "he", false)));
        REQUIRE(tcp_send_all(fd, ws_build_frame(0x0, "llo", true)));
        std::uint8_t op = 0;
        std::string  payload;
        REQUIRE(ws_read_frame(fd, op, payload));
        CHECK_EQ(static_cast<int>(op), 0x1);
        CHECK_EQ(payload, std::string{"hello"});
    }

    // --- close 握手 ---
    {
        std::string close_payload;
        close_payload.push_back(static_cast<char>(0x03));
        close_payload.push_back(static_cast<char>(0xE8));   // 1000
        REQUIRE(tcp_send_all(fd, ws_build_frame(0x8, close_payload)));
        std::uint8_t op = 0;
        std::string  payload;
        CHECK(ws_read_frame(fd, op, payload));
        CHECK_EQ(static_cast<int>(op), 0x8);
    }

    ::close(fd);
    srv->stop();
}


// =============================================================================
//  WS：协议错误（RSV 非 0）必须回调 on_close，且恰好一次
// =============================================================================
void test_websocket_protocol_error_closes_once()
{
    g_case = "ws protocol error on_close";

    httpmech::ServerConfig cfg;
    cfg.local       = {"127.0.0.1", 0};
    cfg.emit_date   = false;
    cfg.server_name = "httpmech-ut";

    auto router = std::make_shared<httpmech::Router>();
    auto closes = std::make_shared<std::atomic<int>>(0);
    auto code   = std::make_shared<std::atomic<int>>(0);

    httpmech::WebSocketHandlers ws;
    ws.on_close = [closes, code](httpmech::WebSocketSession&, std::uint16_t c,
                                 std::string_view) {
        closes->fetch_add(1);
        code->store(static_cast<int>(c));
    };
    router->websocket("/ws", std::move(ws));

    auto srv = httpmech::HttpServer::create(cfg, router);
    REQUIRE(srv != nullptr);
    REQUIRE(!srv->start());
    const std::uint16_t port = srv->local().port();
    REQUIRE(port != 0);

    const int fd = tcp_connect("127.0.0.1", port);
    REQUIRE(fd >= 0);

    const std::string req =
        "GET /ws HTTP/1.1\r\nHost: t\r\nUpgrade: websocket\r\n"
        "Connection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n";
    REQUIRE(tcp_send_all(fd, req));

    std::string head;
    char        c = 0;
    while (head.find("\r\n\r\n") == std::string::npos) {
        if (!tcp_recv_exact(fd, &c, 1)) {
            break;
        }
        head.push_back(c);
    }
    CHECK(head.rfind("HTTP/1.1 101", 0) == 0);

    // RSV1 = 1（0x41 = FIN|RSV1|text）：没有协商任何扩展，属于协议错误
    REQUIRE(tcp_send_all(fd, ws_build_frame(0x41, "x")));

    std::uint8_t op = 0;
    std::string  payload;
    CHECK(ws_read_frame(fd, op, payload));
    CHECK_EQ(static_cast<int>(op), 0x8);
    if (payload.size() >= 2) {
        const auto got = static_cast<int>((static_cast<std::uint8_t>(payload[0]) << 8) |
                                          static_cast<std::uint8_t>(payload[1]));
        CHECK_EQ(got, 1002);
    }

    // 协议错误以前一次 on_close 都不回调（状态先被置 closed，收口以为来晚了）
    for (int i = 0; i < 200 && closes->load() == 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK_EQ(closes->load(), 1);
    CHECK_EQ(code->load(), 1002);

    ::close(fd);
    srv->stop();
}


// =============================================================================
//  P1-2：服务端主动关闭（协议错误）后连接计数必须归零
// =============================================================================
void test_connection_count_after_protocol_error()
{
    g_case = "connection count after protocol error";

    httpmech::ServerConfig cfg;
    cfg.local       = {"127.0.0.1", 0};
    cfg.emit_date   = false;
    cfg.server_name = "httpmech-ut";

    auto router = std::make_shared<httpmech::Router>();
    router->get("/", [](const httpmech::HttpRequest&, httpmech::ResponseWriter& out) {
        out.end();
    });

    auto srv = httpmech::HttpServer::create(cfg, router);
    REQUIRE(srv != nullptr);
    REQUIRE(!srv->start());
    const std::uint16_t port = srv->local().port();
    REQUIRE(port != 0);

    const int fd = tcp_connect("127.0.0.1", port);
    REQUIRE(fd >= 0);
    REQUIRE(tcp_send_all(fd, "GARBAGE\r\n\r\n"));   // 非法请求行 → 400 + close

    // 等连接被服务端收掉；以前 close_now() 先置 m_closed，on_close 不再减计数，
    // connection_count() 永久停在 1。
    bool zero = false;
    for (int i = 0; i < 300; ++i) {
        if (srv->connection_count() == 0) {
            zero = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(zero);

    ::close(fd);
    srv->stop();
}

// =============================================================================
//  P2-4：64 位长度最高位为 1（RFC 6455 §5.2 禁止）→ 协议错误 1002
// =============================================================================
void test_ws_64bit_length_with_msb()
{
    g_case = "ws 64-bit length msb";

    httpmech::ServerConfig cfg;
    cfg.local       = {"127.0.0.1", 0};
    cfg.emit_date   = false;
    cfg.server_name = "httpmech-ut";

    auto router = std::make_shared<httpmech::Router>();
    httpmech::WebSocketHandlers ws;
    ws.on_message = [](httpmech::WebSocketSession& s, httpmech::span<const std::uint8_t> d,
                       bool) { s.send_binary(d); };
    router->websocket("/ws", std::move(ws));

    auto srv = httpmech::HttpServer::create(cfg, router);
    REQUIRE(srv != nullptr);
    REQUIRE(!srv->start());
    const std::uint16_t port = srv->local().port();
    REQUIRE(port != 0);

    const int fd = tcp_connect("127.0.0.1", port);
    REQUIRE(fd >= 0);
    const std::string req =
        "GET /ws HTTP/1.1\r\nHost: t\r\nUpgrade: websocket\r\n"
        "Connection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n";
    REQUIRE(tcp_send_all(fd, req));

    std::string head;
    char        c = 0;
    while (head.find("\r\n\r\n") == std::string::npos) {
        if (!tcp_recv_exact(fd, &c, 1)) {
            break;
        }
        head.push_back(c);
    }
    CHECK(head.rfind("HTTP/1.1 101", 0) == 0);

    // 帧头：FIN|text、masked、长度=127、8 字节长度为 0x8000000000000000
    std::string frame;
    frame.push_back(static_cast<char>(0x81));
    frame.push_back(static_cast<char>(0x80 | 127));
    frame.push_back(static_cast<char>(0x80));   // 最高位 = 1
    for (int i = 0; i < 7; ++i) {
        frame.push_back(static_cast<char>(0));
    }
    const char mask[4] = {0x37, static_cast<char>(0xFA), 0x21, 0x3D};
    frame.append(mask, 4);
    REQUIRE(tcp_send_all(fd, frame));

    std::uint8_t op = 0;
    std::string  payload;
    CHECK(ws_read_frame(fd, op, payload));
    CHECK_EQ(static_cast<int>(op), 0x8);
    if (payload.size() >= 2) {
        CHECK_EQ(static_cast<int>((static_cast<std::uint8_t>(payload[0]) << 8) |
                                  static_cast<std::uint8_t>(payload[1])),
                 1002);
    }

    ::close(fd);
    srv->stop();
}

// =============================================================================
//  P2-5：max_message_bytes / max_frame_bytes = 0 表示「不限」
// =============================================================================
void test_ws_zero_limits_mean_unlimited()
{
    g_case = "ws zero limits";

    httpmech::ServerConfig cfg;
    cfg.local                    = {"127.0.0.1", 0};
    cfg.emit_date                = false;
    cfg.server_name              = "httpmech-ut";
    cfg.websocket.max_message_bytes = 0;
    cfg.websocket.max_frame_bytes   = 0;

    auto router = std::make_shared<httpmech::Router>();
    httpmech::WebSocketHandlers ws;
    ws.on_message = [](httpmech::WebSocketSession& s, httpmech::span<const std::uint8_t> d,
                       bool is_text) {
        if (is_text) {
            s.send_text(std::string_view{reinterpret_cast<const char*>(d.data()), d.size()});
        } else {
            s.send_binary(d);
        }
    };
    router->websocket("/ws", std::move(ws));

    auto srv = httpmech::HttpServer::create(cfg, router);
    REQUIRE(srv != nullptr);
    REQUIRE(!srv->start());
    const std::uint16_t port = srv->local().port();
    REQUIRE(port != 0);

    const int fd = tcp_connect("127.0.0.1", port);
    REQUIRE(fd >= 0);
    const std::string req =
        "GET /ws HTTP/1.1\r\nHost: t\r\nUpgrade: websocket\r\n"
        "Connection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n";
    REQUIRE(tcp_send_all(fd, req));

    std::string head;
    char        c = 0;
    while (head.find("\r\n\r\n") == std::string::npos) {
        if (!tcp_recv_exact(fd, &c, 1)) {
            break;
        }
        head.push_back(c);
    }
    CHECK(head.rfind("HTTP/1.1 101", 0) == 0);

    REQUIRE(tcp_send_all(fd, ws_build_frame(0x1, "hi")));
    std::uint8_t op = 0;
    std::string  payload;
    CHECK(ws_read_frame(fd, op, payload));
    CHECK_EQ(static_cast<int>(op), 0x1);
    CHECK_EQ(payload, std::string{"hi"});

    ::close(fd);
    srv->stop();
}

// =============================================================================
//  P2-6：应用自己设置 Connection: close —— 不能出现两个同名头，且必须关连接
// =============================================================================
void test_response_connection_header_not_duplicated()
{
    g_case = "response Connection header";

    httpmech::ServerConfig cfg;
    cfg.local       = {"127.0.0.1", 0};
    cfg.emit_date   = false;
    cfg.server_name = "httpmech-ut";

    auto router = std::make_shared<httpmech::Router>();
    router->get("/", [](const httpmech::HttpRequest&, httpmech::ResponseWriter& out) {
        out.set_header("Connection", "close");
        out.write("bye");
        out.end();
    });

    auto srv = httpmech::HttpServer::create(cfg, router);
    REQUIRE(srv != nullptr);
    REQUIRE(!srv->start());
    const std::uint16_t port = srv->local().port();
    REQUIRE(port != 0);

    const int fd = tcp_connect("127.0.0.1", port);
    REQUIRE(fd >= 0);
    REQUIRE(tcp_send_all(fd, "GET / HTTP/1.1\r\nHost: t\r\n\r\n"));

    std::string head;
    char        c = 0;
    while (head.find("\r\n\r\n") == std::string::npos) {
        if (!tcp_recv_exact(fd, &c, 1)) {
            break;
        }
        head.push_back(c);
    }
    REQUIRE(head.find("Connection: close") != std::string::npos);

    // 同名头只能出现一次
    std::size_t n = 0;
    std::size_t pos = 0;
    while ((pos = head.find("Connection:", pos)) != std::string::npos) {
        ++n;
        pos += 11;
    }
    CHECK_EQ(n, std::size_t{1});

    ::close(fd);
    srv->stop();
}


// =============================================================================
//  Runtime 注入：server 与 HttpClient 共用一份应用指定的 io 运行时
// =============================================================================
void test_runtime_injection()
{
    g_case = "runtime injection";

    netmech::Runtime::Options opt;
    opt.io_threads = 1;
    auto rt = netmech::Runtime::create(opt);
    REQUIRE(rt != nullptr);

    httpmech::ServerConfig scfg;
    scfg.local       = {"127.0.0.1", 0};
    scfg.emit_date   = false;
    scfg.server_name = "httpmech-ut";
    scfg.runtime     = rt;

    auto router = std::make_shared<httpmech::Router>();
    router->get("/", [](const httpmech::HttpRequest&, httpmech::ResponseWriter& out) {
        out.write("ok");
        out.end();
    });

    auto srv = httpmech::HttpServer::create(scfg, router);
    REQUIRE(srv != nullptr);
    REQUIRE(!srv->start());

    httpmech::ClientConfig ccfg;
    ccfg.remote  = {"127.0.0.1", srv->local().port()};
    ccfg.runtime = rt;

    auto cli = httpmech::HttpClient::create(ccfg);
    REQUIRE(cli != nullptr);

    auto w = std::make_shared<Waiter>();
    auto h = std::make_shared<SyncHandler>(w);
    httpmech::RequestSpec spec;
    spec.target = "/";
    REQUIRE(cli->request(std::move(spec), h));
    REQUIRE(w->wait());
    CHECK(!h->ec);
    CHECK_EQ(static_cast<int>(h->status), 200);
    CHECK_EQ(h->body, std::string{"ok"});
    CHECK(rt->running());
    CHECK_EQ(rt->io_threads(), std::size_t{1});

    cli->close();
    srv->stop();
    rt->shutdown();
    CHECK(!rt->running());
}


// =============================================================================
//  P2-：超过 max_buffered_response 自动切 Transfer-Encoding: chunked
//       （头文件一直这么承诺，但实现里此前没有流式路径）
// =============================================================================
void test_response_chunked_streaming()
{
    g_case = "response chunked streaming";

    httpmech::ServerConfig cfg;
    cfg.local                 = {"127.0.0.1", 0};
    cfg.emit_date             = false;
    cfg.server_name           = "httpmech-ut";
    cfg.max_buffered_response = 64;   // 测试用：很小的阈值

    auto router = std::make_shared<httpmech::Router>();
    router->get("/big", [](const httpmech::HttpRequest&, httpmech::ResponseWriter& out) {
        const std::string piece(100, 'a');
        for (int i = 0; i < 5; ++i) {
            CHECK(out.write(piece));
        }
        out.end();
    });

    auto srv = httpmech::HttpServer::create(cfg, router);
    REQUIRE(srv != nullptr);
    REQUIRE(!srv->start());
    const std::uint16_t port = srv->local().port();
    REQUIRE(port != 0);

    const int fd = tcp_connect("127.0.0.1", port);
    REQUIRE(fd >= 0);
    REQUIRE(tcp_send_all(fd, "GET /big HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n"));

    std::string resp;
    char        buf[4096];
    for (;;) {
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n > 0) {
            resp.append(buf, static_cast<std::size_t>(n));
            continue;
        }
        break;
    }
    ::close(fd);

    const std::size_t head_end = resp.find("\r\n\r\n");
    REQUIRE(head_end != std::string::npos);
    const std::string head = resp.substr(0, head_end + 4);
    CHECK(head.find("Transfer-Encoding: chunked") != std::string::npos);
    CHECK(head.find("Content-Length:") == std::string::npos);

    // 手工解 chunked
    std::string body;
    std::size_t pos = head_end + 4;
    bool        ok  = false;
    for (;;) {
        const auto eol = resp.find("\r\n", pos);
        if (eol == std::string::npos) {
            break;
        }
        const std::size_t sz = static_cast<std::size_t>(
            std::stoul(resp.substr(pos, eol - pos), nullptr, 16));
        pos = eol + 2;
        if (sz == 0) {
            ok = true;
            break;
        }
        REQUIRE(pos + sz + 2 <= resp.size());
        body.append(resp, pos, sz);
        pos += sz + 2;
    }
    CHECK(ok);
    CHECK_EQ(body.size(), std::size_t{500});
    CHECK(body == std::string(500, 'a'));
}

void test_server_e2e()
{
    g_case = "server e2e";

    httpmech::ServerConfig cfg;
    cfg.local           = {"127.0.0.1", 0};   // 端口 0：交给系统，再问 local()
    cfg.emit_date       = false;
    cfg.server_name     = "httpmech-ut";

    auto router = std::make_shared<httpmech::Router>();
    router->get("/api/status", [](const httpmech::HttpRequest& req,
                                  httpmech::ResponseWriter& out) {
        out.set_content_type("application/json");
        out.write(std::string{R"({"ok":true,"path":")"} + std::string{req.path} + R"("})");
        out.end();
    });
    router->post("/api/echo", [](const httpmech::HttpRequest& req,
                                 httpmech::ResponseWriter& out) {
        out.write(httpmech::span<const std::uint8_t>{
            req.body.data(), req.body.size()});
        out.end();
    });

    auto srv  = httpmech::HttpServer::create(cfg, router);
    CHECK(srv != nullptr);
    const auto ec = srv->start();
    CHECK(!ec);
    CHECK(srv->running());

    // 端口 0 的场景：local() 必须给出系统分配的真实端口
    const std::uint16_t port = srv->local().port();
    CHECK(port != 0);

    // --- 1) 基本 GET ---
    int fd = tcp_connect("127.0.0.1", port);
    CHECK(fd >= 0);
    if (fd >= 0) {
        const std::string r1 = tcp_roundtrip(
            fd, "GET /api/status HTTP/1.1\r\nHost: t\r\n\r\n");
        CHECK(r1.rfind("HTTP/1.1 200 OK", 0) == 0);
        CHECK(r1.find(R"({"ok":true,"path":"/api/status"})") != std::string::npos);
        CHECK(r1.find("Connection: keep-alive") != std::string::npos);

        // --- 2) 同一条连接上再来一个 POST（keep-alive 复用）---
        const std::string body = "hello-body";
        const std::string r2 = tcp_roundtrip(
            fd, "POST /api/echo HTTP/1.1\r\nHost: t\r\nContent-Length: " +
                    std::to_string(body.size()) + "\r\n\r\n" + body);
        CHECK(r2.rfind("HTTP/1.1 200 OK", 0) == 0);
        CHECK(r2.find(body) != std::string::npos);

        // --- 3) 未匹配路由 → 404 ---
        const std::string r3 = tcp_roundtrip(
            fd, "GET /nope HTTP/1.1\r\nHost: t\r\n\r\n");
        CHECK(r3.rfind("HTTP/1.1 404", 0) == 0);

        // --- 4) 方法不匹配 → 405 + Allow ---
        const std::string r4 = tcp_roundtrip(
            fd, "DELETE /api/status HTTP/1.1\r\nHost: t\r\n\r\n");
        CHECK(r4.rfind("HTTP/1.1 405", 0) == 0);
        CHECK(r4.find("Allow: GET") != std::string::npos);

        ::close(fd);
    }

    CHECK(srv->requests_total() >= 4);
    CHECK(srv->protocol_errors_total() == 0);

    srv->stop();
    CHECK(!srv->running());

    // 停止后端口应当被释放：同一个端口可以再被别人监听
    auto srv2  = httpmech::HttpServer::create(cfg, router);
    // 用刚才那个端口重新起一个
    httpmech::ServerConfig cfg2 = cfg;
    cfg2.local = {"127.0.0.1", port};
    auto srv3 = httpmech::HttpServer::create(cfg2, router);
    CHECK(srv3 != nullptr);
    CHECK(!srv3->start());
    CHECK_EQ(srv3->local().port(), port);
    srv3->stop();
}

// =============================================================================
//  M1 回归：协议错误必须回映射后的状态码（400/431），不能被 500 兜底覆盖
// =============================================================================
void test_protocol_error_status_codes()
{
    g_case = "protocol error status codes";

    httpmech::ServerConfig cfg;
    cfg.local       = {"127.0.0.1", 0};
    cfg.emit_date   = false;
    cfg.server_name = "httpmech-ut";
    cfg.limits.max_header_bytes = 32;   // 调小头部上限便于触发 431

    auto router = std::make_shared<httpmech::Router>();
    router->get("/", [](const httpmech::HttpRequest&, httpmech::ResponseWriter& out) {
        out.end();
    });
    auto srv = httpmech::HttpServer::create(cfg, router);
    REQUIRE(srv != nullptr);
    REQUIRE(!srv->start());
    const std::uint16_t port = srv->local().port();
    REQUIRE(port != 0);

    // 1) 非法请求行 → 400（以前被 finish_writer 的 !ended→500 覆盖成 500）
    {
        const int fd = tcp_connect("127.0.0.1", port);
        REQUIRE(fd >= 0);
        const std::string r = tcp_roundtrip(fd, "GARBAGE\r\n\r\n");
        CHECK(r.rfind("HTTP/1.1 400", 0) == 0);
        ::close(fd);
    }

    // 2) 头部超限（完整头块 > max_header_bytes）→ 431
    {
        const int fd = tcp_connect("127.0.0.1", port);
        REQUIRE(fd >= 0);
        const std::string big =
            "GET / HTTP/1.1\r\nHost: " + std::string(40, 'a') + "\r\n\r\n";
        const std::string r = tcp_roundtrip(fd, big);
        CHECK(r.rfind("HTTP/1.1 431", 0) == 0);
        ::close(fd);
    }

    srv->stop();
}

// =============================================================================
//  M4 回归：validate_utf8=true 时非法 UTF-8 文本帧 → 1007；合法帧正常回显
// =============================================================================
void test_ws_validate_utf8()
{
    g_case = "ws validate_utf8";

    httpmech::ServerConfig cfg;
    cfg.local       = {"127.0.0.1", 0};
    cfg.emit_date   = false;
    cfg.server_name = "httpmech-ut";
    cfg.websocket.validate_utf8 = true;   // 以前是死配置，从不读取

    auto router = std::make_shared<httpmech::Router>();
    httpmech::WebSocketHandlers ws;
    ws.on_message = [](httpmech::WebSocketSession& s,
                       httpmech::span<const std::uint8_t> data, bool is_text) {
        if (is_text) {
            s.send_text(std::string_view{reinterpret_cast<const char*>(data.data()), data.size()});
        }
    };
    router->websocket("/ws", std::move(ws));
    auto srv = httpmech::HttpServer::create(cfg, router);
    REQUIRE(srv != nullptr);
    REQUIRE(!srv->start());
    const std::uint16_t port = srv->local().port();
    REQUIRE(port != 0);

    const std::string key = "dGhlIHNhbXBsZSBub25jZQ==";
    const std::string hs =
        "GET /ws HTTP/1.1\r\nHost: t\r\nUpgrade: websocket\r\n"
        "Connection: Upgrade\r\nSec-WebSocket-Key: " + key + "\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n";

    // 1) 非法 UTF-8（0xFF 不是合法首字节）→ close 1007
    {
        const int fd = tcp_connect("127.0.0.1", port);
        REQUIRE(fd >= 0);
        REQUIRE(tcp_send_all(fd, hs));
        std::string head;
        char c = 0;
        while (head.find("\r\n\r\n") == std::string::npos) {
            if (!tcp_recv_exact(fd, &c, 1)) { break; }
            head.push_back(c);
        }
        REQUIRE(head.rfind("HTTP/1.1 101", 0) == 0);
        REQUIRE(tcp_send_all(fd, ws_build_frame(0x1, std::string("\xFF\xFE", 2))));
        std::uint8_t op = 0;
        std::string  payload;
        REQUIRE(ws_read_frame(fd, op, payload));
        CHECK_EQ(static_cast<int>(op), 0x8);          // close
        REQUIRE(payload.size() >= 2);
        const std::uint16_t code =
            static_cast<std::uint16_t>((static_cast<std::uint8_t>(payload[0]) << 8) |
                                       static_cast<std::uint8_t>(payload[1]));
        CHECK_EQ(static_cast<int>(code), 1007);
        ::close(fd);
    }

    // 2) 合法 UTF-8（"hello" + 中文）→ 正常回显
    {
        const int fd = tcp_connect("127.0.0.1", port);
        REQUIRE(fd >= 0);
        REQUIRE(tcp_send_all(fd, hs));
        std::string head;
        char c = 0;
        while (head.find("\r\n\r\n") == std::string::npos) {
            if (!tcp_recv_exact(fd, &c, 1)) { break; }
            head.push_back(c);
        }
        REQUIRE(head.rfind("HTTP/1.1 101", 0) == 0);
        const std::string ok = "hello \xE4\xB8\xAD\xE6\x96\x87";   // hello 中文
        REQUIRE(tcp_send_all(fd, ws_build_frame(0x1, ok)));
        std::uint8_t op = 0;
        std::string  payload;
        REQUIRE(ws_read_frame(fd, op, payload));
        CHECK_EQ(static_cast<int>(op), 0x1);
        CHECK_EQ(payload, ok);
        ::close(fd);
    }

    srv->stop();
}

// =============================================================================
//  M2 回归：应用主动 close() 只发一帧 close（以前发两帧，违反 RFC 6455）
// =============================================================================
void test_ws_app_close_single_frame()
{
    g_case = "ws app close single frame";

    httpmech::ServerConfig cfg;
    cfg.local       = {"127.0.0.1", 0};
    cfg.emit_date   = false;
    cfg.server_name = "httpmech-ut";

    auto router = std::make_shared<httpmech::Router>();
    httpmech::WebSocketHandlers ws;
    ws.on_message = [](httpmech::WebSocketSession& s,
                       httpmech::span<const std::uint8_t>, bool) {
        s.close(1000, "bye");   // 应用主动关
    };
    router->websocket("/ws", std::move(ws));
    auto srv = httpmech::HttpServer::create(cfg, router);
    REQUIRE(srv != nullptr);
    REQUIRE(!srv->start());
    const std::uint16_t port = srv->local().port();
    REQUIRE(port != 0);

    const int fd = tcp_connect("127.0.0.1", port);
    REQUIRE(fd >= 0);
    const std::string key = "dGhlIHNhbXBsZSBub25jZQ==";
    REQUIRE(tcp_send_all(fd,
        "GET /ws HTTP/1.1\r\nHost: t\r\nUpgrade: websocket\r\n"
        "Connection: Upgrade\r\nSec-WebSocket-Key: " + key + "\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n"));
    std::string head;
    char c = 0;
    while (head.find("\r\n\r\n") == std::string::npos) {
        if (!tcp_recv_exact(fd, &c, 1)) { break; }
        head.push_back(c);
    }
    REQUIRE(head.rfind("HTTP/1.1 101", 0) == 0);

    REQUIRE(tcp_send_all(fd, ws_build_frame(0x1, "trigger")));

    // 读尽所有帧直到连接关闭，统计 close 帧个数。修前会收到 2 帧 close。
    int close_frames = 0;
    for (;;) {
        std::uint8_t op = 0;
        std::string  payload;
        if (!ws_read_frame(fd, op, payload)) {
            break;
        }
        if (op == 0x8) {
            ++close_frames;
            // 回一帧 close 让服务端尽快收尾（否则等 2s 兖底）
            std::string cp;
            cp.push_back(static_cast<char>(0x03));
            cp.push_back(static_cast<char>(0xE8));
            tcp_send_all(fd, ws_build_frame(0x8, cp));
        }
    }
    CHECK_EQ(close_frames, 1);

    ::close(fd);
    srv->stop();
}

// =============================================================================
//  静态文件：端到端（用本块内的 POSIX socket 辅助函数）
// =============================================================================
void test_static_file_e2e()
{
    g_case = "static file e2e";
    namespace fs = std::filesystem;
    using namespace httpmech;

    std::error_code fec;
    const fs::path dir = fs::temp_directory_path(fec) / "httpmech_static_ut";
    if (fec) { CHECK(false); return; }
    fs::remove_all(dir, fec);
    fs::create_directories(dir / "sub", fec);

    const std::string payload = "0123456789abcdef";
    { std::ofstream f{dir / "hello.txt", std::ios::binary}; f << payload; }
    { std::ofstream f{dir / "index.html", std::ios::binary}; f << "<h1>hi</h1>"; }
    { std::ofstream f{dir / "sub" / "index.html", std::ios::binary}; f << "SUBINDEX"; }

    StaticFileConfig sf;
    sf.root        = dir.string();
    sf.mount_point = "/static";
    // max_file_bytes 默认 0 = 不限制（阶段 3 起不再是内存约束）
    sf.extra_headers.set("Cache-Control", "public, max-age=60");

    ServerConfig cfg;
    cfg.local                 = {"127.0.0.1", 0};
    cfg.emit_date             = false;
    cfg.server_name           = "httpmech-ut";
    cfg.max_buffered_response = sf.max_file_bytes;

    auto router = std::make_shared<Router>();
    router->get("/api/status", [](const HttpRequest&, ResponseWriter& out) {
        out.set_content_type("application/json");
        out.write(R"({"ok":true})");
        out.end();
    });
    auto files = mount_static(router, std::move(sf));
    CHECK(files->valid());

    auto srv = HttpServer::create(cfg, router);
    REQUIRE(srv != nullptr);
    CHECK(!srv->start());
    const std::uint16_t port = srv->local().port();
    CHECK(port != 0);

    // 每条请求单独建连接并显式 close，HEAD 等无 body 的响应靠 FIN 收尾。
    auto request = [port](const std::string& head) {
        const int fd = tcp_connect("127.0.0.1", port);
        if (fd < 0) { return std::string{}; }
        const std::string r =
            tcp_roundtrip(fd, head + "Host: t\r\nConnection: close\r\n\r\n");
        ::close(fd);
        return r;
    };
    auto header = [](const std::string& r, const char* name) {
        const std::string key = std::string{name} + ": ";
        const auto p = r.find(key);
        if (p == std::string::npos) { return std::string{}; }
        const auto e = r.find("\r\n", p);
        return e == std::string::npos
                   ? std::string{}
                   : r.substr(p + key.size(), e - p - key.size());
    };

    // 1) 基本 GET
    auto r = request("GET /static/hello.txt HTTP/1.1\r\n");
    CHECK(r.rfind("HTTP/1.1 200 OK", 0) == 0);
    CHECK_EQ(header(r, "Content-Length"), std::to_string(payload.size()));
    CHECK_EQ(header(r, "Content-Type"), std::string{"text/plain"});
    CHECK_EQ(header(r, "Cache-Control"), std::string{"public, max-age=60"});
    CHECK(r.find("Accept-Ranges: bytes") != std::string::npos);
    CHECK(r.find("\r\n\r\n" + payload) != std::string::npos);
    const std::string etag = header(r, "ETag");
    const std::string lm   = header(r, "Last-Modified");
    CHECK(!etag.empty());
    CHECK(!lm.empty());

    // 2) mount 段边界 + 精确路由优先
    CHECK(request("GET / HTTP/1.1\r\n").rfind("HTTP/1.1 404", 0) == 0);
    CHECK(request("GET /statics/x HTTP/1.1\r\n").rfind("HTTP/1.1 404", 0) == 0);
    r = request("GET /api/status HTTP/1.1\r\n");
    CHECK(r.rfind("HTTP/1.1 200 OK", 0) == 0);
    CHECK(r.find(R"({"ok":true})") != std::string::npos);

    // 3) 目录索引 / 301 / 404
    r = request("GET /static/ HTTP/1.1\r\n");
    CHECK(r.rfind("HTTP/1.1 200 OK", 0) == 0);
    CHECK(r.find("<h1>hi</h1>") != std::string::npos);
    r = request("GET /static/sub HTTP/1.1\r\n");
    CHECK(r.rfind("HTTP/1.1 301", 0) == 0);
    CHECK_EQ(header(r, "Location"), std::string{"/static/sub/"});
    CHECK(request("GET /static/sub/ HTTP/1.1\r\n").find("SUBINDEX") != std::string::npos);
    CHECK(request("GET /static/missing.txt HTTP/1.1\r\n").rfind("HTTP/1.1 404", 0) == 0);

    // 4) HEAD：只发长度，不发 body
    r = request("HEAD /static/hello.txt HTTP/1.1\r\n");
    CHECK(r.rfind("HTTP/1.1 200 OK", 0) == 0);
    CHECK_EQ(header(r, "Content-Length"), std::to_string(payload.size()));
    CHECK(r.find("\r\n\r\n" + payload) == std::string::npos);

    // 5) 单段 Range / 416 / 条件请求
    r = request("GET /static/hello.txt HTTP/1.1\r\nRange: bytes=0-4\r\n");
    CHECK(r.rfind("HTTP/1.1 206", 0) == 0);
    CHECK_EQ(header(r, "Content-Range"), std::string{"bytes 0-4/16"});
    CHECK_EQ(header(r, "Content-Length"), std::string{"5"});
    CHECK(r.find("\r\n\r\n01234") != std::string::npos);
    r = request("GET /static/hello.txt HTTP/1.1\r\nRange: bytes=-4\r\n");
    CHECK(r.rfind("HTTP/1.1 206", 0) == 0);
    CHECK(r.find("\r\n\r\ncdef") != std::string::npos);
    r = request("GET /static/hello.txt HTTP/1.1\r\nRange: bytes=100-200\r\n");
    CHECK(r.rfind("HTTP/1.1 416", 0) == 0);
    CHECK_EQ(header(r, "Content-Range"), std::string{"bytes */16"});
    CHECK(request("GET /static/hello.txt HTTP/1.1\r\nIf-None-Match: " + etag + "\r\n")
              .rfind("HTTP/1.1 304", 0) == 0);
    CHECK(request("GET /static/hello.txt HTTP/1.1\r\nIf-None-Match: *\r\n")
              .rfind("HTTP/1.1 304", 0) == 0);
    CHECK(request("GET /static/hello.txt HTTP/1.1\r\nIf-Modified-Since: " + lm + "\r\n")
              .rfind("HTTP/1.1 304", 0) == 0);

    // 5b) 阶段 4：多段 Range / 段数上限 / If-Range 强校验
    r = request("GET /static/hello.txt HTTP/1.1\r\nRange: bytes=0-3,8-11\r\n");
    CHECK(r.rfind("HTTP/1.1 206", 0) == 0);
    CHECK(r.find("Content-Type: multipart/byteranges; boundary=") != std::string::npos);
    CHECK(r.find("Content-Range: bytes 0-3/16") != std::string::npos);
    CHECK(r.find("Content-Range: bytes 8-11/16") != std::string::npos);
    CHECK(r.find("\r\n\r\n0123\r\n") != std::string::npos);
    CHECK(r.find("\r\n\r\n89ab\r\n") != std::string::npos);
    CHECK(r.find("--httpmech-") != std::string::npos);
    {
        const auto he = r.find("\r\n\r\n");
        REQUIRE(he != std::string::npos);
        CHECK(r.substr(0, he).find("Content-Range:") == std::string::npos);
        CHECK_EQ(header(r, "Content-Length"), std::to_string(r.size() - he - 4));
    }
    {
        std::string many = "Range: bytes=";
        for (int i = 0; i < 40; ++i) {
            if (i != 0) { many += ","; }
            many += "0-0";
        }
        many += "\r\n";
        CHECK(request("GET /static/hello.txt HTTP/1.1\r\n" + many)
                  .rfind("HTTP/1.1 416", 0) == 0);
    }
    r = request("GET /static/hello.txt HTTP/1.1\r\nRange: bytes=0-4\r\n"
                "If-Range: \"deadbeef\"\r\n");
    CHECK(r.rfind("HTTP/1.1 200 OK", 0) == 0);   // 校验器不匹配 → 忽略 Range
    CHECK(r.find("\r\n\r\n0123456789abcdef") != std::string::npos);

    // 6) 路径穿越 / 方法限制
    CHECK(request("GET /static/../hello.txt HTTP/1.1\r\n")
              .rfind("HTTP/1.1 403", 0) == 0);
    CHECK(request("GET /static/%2e%2e/hello.txt HTTP/1.1\r\n")
              .rfind("HTTP/1.1 403", 0) == 0);
    r = request("POST /static/hello.txt HTTP/1.1\r\n");
    CHECK(r.rfind("HTTP/1.1 405", 0) == 0);
    CHECK_EQ(header(r, "Allow"), std::string{"GET, HEAD"});

    srv->stop();
    fs::remove_all(dir, fec);
}

// =============================================================================
//  阶段 2：异步响应体（POSIX e2e）
// =============================================================================
void test_body_provider_e2e()
{
    g_case = "body provider e2e";
    using namespace httpmech;

    std::string big(1024 * 1024 + 123, '\0');
    for (std::size_t i = 0; i < big.size(); ++i) {
        big[i] = static_cast<char>('A' + (i % 26));
    }

    ServerConfig cfg;
    cfg.local                 = {"127.0.0.1", 0};
    cfg.emit_date             = false;
    cfg.server_name           = "httpmech-ut";
    cfg.max_buffered_response = 64 * 1024;        // 故意远小于文件：不许切 chunked
    cfg.max_send_queue_bytes  = 2 * 1024 * 1024;

    std::atomic<int>           after_calls{0};
    std::atomic<std::size_t>   after_bytes{0};
    std::atomic<std::uint16_t> after_status{0};
    std::atomic<int>           provider_chunks{0};

    auto router = std::make_shared<Router>();
    // Router::get() 不自动服务 HEAD，两个方法都要注册（与 cpp-httplib 不同）。
    auto big_handler = [&](const HttpRequest&, ResponseWriter& out) {
        out.set_content_type("application/octet-stream");
        out.set_body_provider(BodyProviderSpec{
            big.size(),
            [&](std::uint64_t off, std::size_t len, DataSink& sink) {
                ++provider_chunks;
                const auto n = (std::min)(len,
                    big.size() - static_cast<std::size_t>(off));
                if (n == 0) { return true; }
                return sink.write(span<const std::uint8_t>{
                    reinterpret_cast<const std::uint8_t*>(big.data() + off), n});
            }});
        out.end();
    };
    router->get("/big", big_handler);
    router->head("/big", big_handler);
    router->get("/chunked", [](const HttpRequest&, ResponseWriter& out) {
        out.set_content_type("text/plain");
        out.set_body_provider(BodyProviderSpec{
            0,   // 未知长度 → chunked，provider 调 done() 结束
            [](std::uint64_t off, std::size_t len, DataSink& sink) {
                if (off >= 10) { sink.done(); return true; }
                static const char data[] = "0123456789";
                const auto n = (std::min)(len,
                    std::size_t{10} - static_cast<std::size_t>(off));
                return sink.write(std::string_view{data + off, n});
            }});
        out.end();
    });
    router->get("/stuck", [](const HttpRequest&, ResponseWriter& out) {
        out.set_body_provider(BodyProviderSpec{
            100,
            [](std::uint64_t, std::size_t, DataSink&) { return true; }});   // 无进展
        out.end();
    });
    router->after([&](const HttpRequest&, const ResponseSummary& res) {
        after_status.store(res.status);
        after_bytes.store(res.body_bytes);
        ++after_calls;
    });

    auto srv = HttpServer::create(cfg, router);
    REQUIRE(srv != nullptr);
    CHECK(!srv->start());
    const std::uint16_t port = srv->local().port();
    CHECK(port != 0);

    auto header = [](const std::string& r, const char* name) {
        const std::string key = std::string{name} + ": ";
        const auto p = r.find(key);
        if (p == std::string::npos) { return std::string{}; }
        const auto e = r.find("\r\n", p);
        return e == std::string::npos
                   ? std::string{}
                   : r.substr(p + key.size(), e - p - key.size());
    };
    auto recv_to_eof = [](int fd) {
        std::string out;
        char buf[4096];
        for (;;) {
            const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
            if (n <= 0) { break; }
            out.append(buf, static_cast<std::size_t>(n));
        }
        return out;
    };

    // 1) 已知长度的大响应：Content-Length 定帧、内容完整、分多块投递
    {
        const int fd = tcp_connect("127.0.0.1", port);
        REQUIRE(fd >= 0);
        const std::string r = tcp_roundtrip(
            fd, "GET /big HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n");
        ::close(fd);
        CHECK(r.rfind("HTTP/1.1 200 OK", 0) == 0);
        CHECK(r.find("Transfer-Encoding") == std::string::npos);
        CHECK_EQ(header(r, "Content-Length"), std::to_string(big.size()));
        const auto pos = r.find("\r\n\r\n");
        REQUIRE(pos != std::string::npos);
        CHECK(r.substr(pos + 4) == big);
    }
    CHECK(provider_chunks.load() >= 5);

    // after 钩子必须等异步响应真正结束才触发，且统计是累计值
    for (int i = 0; i < 200 && after_calls.load() == 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }
    CHECK_EQ(after_calls.load(), 1);
    CHECK_EQ(after_status.load(), std::uint16_t{200});
    CHECK_EQ(after_bytes.load(), big.size());

    // 2) HEAD：只报长度，不启动状态机（provider_chunks 不应增加）
    const int chunks_before_head = provider_chunks.load();
    {
        const int fd = tcp_connect("127.0.0.1", port);
        REQUIRE(fd >= 0);
        const std::string r = tcp_roundtrip(
            fd, "HEAD /big HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n");
        ::close(fd);
        CHECK(r.rfind("HTTP/1.1 200 OK", 0) == 0);
        CHECK_EQ(header(r, "Content-Length"), std::to_string(big.size()));
        CHECK(r.find("AAAAAAAA") == std::string::npos);
    }
    CHECK_EQ(provider_chunks.load(), chunks_before_head);

    // 3) 未知长度 chunked provider：终止块完整送达
    {
        const int fd = tcp_connect("127.0.0.1", port);
        REQUIRE(fd >= 0);
        const std::string req =
            "GET /chunked HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n";
        CHECK(::send(fd, req.data(), req.size(), 0) > 0);
        const std::string r = recv_to_eof(fd);
        ::close(fd);
        CHECK(r.rfind("HTTP/1.1 200 OK", 0) == 0);
        CHECK(r.find("Transfer-Encoding: chunked") != std::string::npos);
        CHECK(r.find("\r\n\r\na\r\n0123456789\r\n0\r\n\r\n") != std::string::npos);
    }

    // 4) provider 无进展：库要断开，不能死循环，也不能给出完整 body
    {
        const int fd = tcp_connect("127.0.0.1", port);
        REQUIRE(fd >= 0);
        const std::string r = tcp_roundtrip(
            fd, "GET /stuck HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n");
        ::close(fd);
        CHECK(r.rfind("HTTP/1.1 200 OK", 0) == 0);
        const auto pos = r.find("\r\n\r\n");
        REQUIRE(pos != std::string::npos);
        CHECK(r.size() < pos + 4 + 100);
    }

    srv->stop();
}

// =============================================================================
//  阶段 3：静态文件大文件 / 背压 / keep-alive 复用（POSIX e2e）
// =============================================================================
void test_static_file_large_e2e()
{
    g_case = "static file large e2e";
    namespace fs = std::filesystem;
    using namespace httpmech;

    std::error_code fec;
    const fs::path dir = fs::temp_directory_path(fec) / "httpmech_static_large_ut";
    if (fec) { CHECK(false); return; }
    fs::remove_all(dir, fec);
    fs::create_directories(dir, fec);

    std::string big(2 * 1024 * 1024 + 77, '\0');
    for (std::size_t i = 0; i < big.size(); ++i) {
        big[i] = static_cast<char>('a' + (i % 26));
    }
    {
        std::ofstream f{dir / "big.bin", std::ios::binary};
        f.write(big.data(), static_cast<std::streamsize>(big.size()));
    }

    StaticFileConfig sf;
    sf.root        = dir.string();
    sf.mount_point = "/files";
    CHECK_EQ(sf.max_file_bytes, std::size_t{0});   // 默认不限制

    ServerConfig cfg;
    cfg.local                 = {"127.0.0.1", 0};
    cfg.emit_date             = false;
    cfg.server_name           = "httpmech-ut";
    cfg.max_buffered_response = 64 * 1024;        // 阶段 1 会冲突，阶段 3 不受影响
    cfg.max_send_queue_bytes  = 1024 * 1024;

    auto router = std::make_shared<Router>();
    router->get("/api/ping", [](const HttpRequest&, ResponseWriter& out) {
        out.set_content_type("text/plain");
        out.write("pong");
        out.end();
    });
    auto files = mount_static(router, std::move(sf));
    REQUIRE(files->valid());

    auto srv = HttpServer::create(cfg, router);
    REQUIRE(srv != nullptr);
    CHECK(!srv->start());
    const std::uint16_t port = srv->local().port();
    CHECK(port != 0);

    auto header = [](const std::string& r, const char* name) {
        const std::string key = std::string{name} + ": ";
        const auto p = r.find(key);
        if (p == std::string::npos) { return std::string{}; }
        const auto e = r.find("\r\n", p);
        return e == std::string::npos
                   ? std::string{}
                   : r.substr(p + key.size(), e - p - key.size());
    };
    auto request = [port](const std::string& head) {
        const int fd = tcp_connect("127.0.0.1", port);
        if (fd < 0) { return std::string{}; }
        const std::string r = tcp_roundtrip(
            fd, head + "Host: t\r\nConnection: close\r\n\r\n");
        ::close(fd);
        return r;
    };
    auto recv_to_eof = [](int fd) {
        std::string out;
        char buf[4096];
        for (;;) {
            const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
            if (n <= 0) { break; }
            out.append(buf, static_cast<std::size_t>(n));
        }
        return out;
    };

    // 1) 2 MiB 文件完整送达，且没有切 chunked
    {
        const auto r = request("GET /files/big.bin HTTP/1.1\r\n");
        CHECK(r.rfind("HTTP/1.1 200 OK", 0) == 0);
        CHECK(r.find("Transfer-Encoding") == std::string::npos);
        CHECK_EQ(header(r, "Content-Length"), std::to_string(big.size()));
        const auto p = r.find("\r\n\r\n");
        REQUIRE(p != std::string::npos);
        CHECK(r.substr(p + 4) == big);
    }

    // 2) 大偏移单段 Range
    {
        const auto r = request(
            "GET /files/big.bin HTTP/1.1\r\nRange: bytes=1048576-1048599\r\n");
        CHECK(r.rfind("HTTP/1.1 206", 0) == 0);
        CHECK_EQ(header(r, "Content-Range"),
                 std::string{"bytes 1048576-1048599/"} + std::to_string(big.size()));
        const auto p = r.find("\r\n\r\n");
        REQUIRE(p != std::string::npos);
        CHECK(r.substr(p + 4) == big.substr(1048576, 24));
    }

    // 3) HEAD 只报长度
    {
        const auto r = request("HEAD /files/big.bin HTTP/1.1\r\n");
        CHECK(r.rfind("HTTP/1.1 200 OK", 0) == 0);
        CHECK_EQ(header(r, "Content-Length"), std::to_string(big.size()));
        CHECK(r.find("abcdefgh") == std::string::npos);
    }

    // 4) 慢客户端：发完请求先不读，过一会儿再收，内容仍完整（背压不丢数据）
    {
        const int fd = tcp_connect("127.0.0.1", port);
        REQUIRE(fd >= 0);
        const std::string req =
            "GET /files/big.bin HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n";
        CHECK(::send(fd, req.data(), req.size(), 0) > 0);
        std::this_thread::sleep_for(std::chrono::milliseconds{150});
        const auto r = recv_to_eof(fd);
        ::close(fd);
        CHECK(r.rfind("HTTP/1.1 200 OK", 0) == 0);
        const auto p = r.find("\r\n\r\n");
        REQUIRE(p != std::string::npos);
        CHECK(r.substr(p + 4) == big);
    }

    // 5) keep-alive 复用：同一连接上「普通路由 → 大文件」都能正确收尾
    {
        const int fd = tcp_connect("127.0.0.1", port);
        REQUIRE(fd >= 0);
        const auto r1 = tcp_roundtrip(fd, "GET /api/ping HTTP/1.1\r\nHost: t\r\n\r\n");
        CHECK(r1.rfind("HTTP/1.1 200 OK", 0) == 0);
        CHECK(r1.find("pong") != std::string::npos);
        const auto r2 = tcp_roundtrip(
            fd, "GET /files/big.bin HTTP/1.1\r\nHost: t\r\n\r\n");
        CHECK(r2.rfind("HTTP/1.1 200 OK", 0) == 0);
        const auto p = r2.find("\r\n\r\n");
        REQUIRE(p != std::string::npos);
        CHECK(r2.substr(p + 4) == big);
        ::close(fd);
    }

    srv->stop();
    fs::remove_all(dir, fec);
}

// =============================================================================
//  异步响应（ResponseWriter::defer + AsyncResponse）：业务线程完成响应
// =============================================================================
void test_async_response_e2e()
{
    g_case = "async response e2e";
    using namespace httpmech;

    ServerConfig cfg;
    cfg.local         = {"127.0.0.1", 0};
    cfg.emit_date     = false;
    cfg.server_name   = "httpmech-ut";
    cfg.async_timeout = std::chrono::milliseconds{100};

    std::atomic<int>           after_calls{0};
    std::atomic<int>           after_status{0};
    std::atomic<std::size_t>   after_bytes{0};
    std::atomic<bool>          status_after_seen{false};
    std::atomic<int>           timeout_after_calls{0};
    std::shared_ptr<std::shared_ptr<AsyncResponse>> dangling_handle =
        std::make_shared<std::shared_ptr<AsyncResponse>>();

    struct Gate {
        std::mutex              mu;
        std::condition_variable cv;
        bool                    armed   = false;
        bool                    release = false;
    };
    auto gate = std::make_shared<Gate>();

    auto router = std::make_shared<Router>();
    router->get("/api/ping", [](const HttpRequest&, ResponseWriter& out) {
        out.set_content_type("text/plain");
        out.write("pong");
        out.end();
    });

    // 普通异步响应：业务线程 30ms 后完成
    router->get("/async", [](const HttpRequest&, ResponseWriter& out) {
        auto ar = out.defer();
        if (!ar) { out.end_status(Status::internal_error, "defer failed"); return; }
        std::thread([ar]() {
            std::this_thread::sleep_for(std::chrono::milliseconds{30});
            ar->set_content_type("text/plain");
            ar->write("async-ok");
            ar->end();
        }).detach();
    });

    // 状态码 + 头 + end_status / 写入顺序
    router->get("/async-status", [](const HttpRequest&, ResponseWriter& out) {
        auto ar = out.defer();
        if (!ar) { out.end_status(Status::internal_error, "defer failed"); return; }
        std::thread([ar]() {
            ar->set_status(201, "Created");
            ar->set_header("X-Async", "yes");
            ar->write("created");
            ar->end();
        }).detach();
    });

    // 异步句柄 + 已有 body provider 通道
    router->get("/async-provider", [](const HttpRequest&, ResponseWriter& out) {
        auto ar = out.defer();
        if (!ar) { out.end_status(Status::internal_error, "defer failed"); return; }
        std::thread([ar]() {
            auto payload = std::make_shared<std::string>("provider-ok");
            ar->set_content_type("application/octet-stream");
            ar->set_body_provider(BodyProviderSpec{
                payload->size(),
                [payload](std::uint64_t off, std::size_t len, DataSink& sink) {
                    if (off >= payload->size()) { return true; }
                    const auto n = (std::min)(len,
                        payload->size() - static_cast<std::size_t>(off));
                    return sink.write(std::string_view{payload->data() + off, n});
                }});
            ar->end();
        }).detach();
    });

    // 业务线程 abort：连接应被关闭且没有完整响应
    router->get("/async-abort", [](const HttpRequest&, ResponseWriter& out) {
        auto ar = out.defer();
        if (!ar) { out.end_status(Status::internal_error, "defer failed"); return; }
        std::thread([ar]() {
            std::this_thread::sleep_for(std::chrono::milliseconds{10});
            ar->abort();
        }).detach();
    });

    // 验证异步等待期间 io 线程没有被阻塞（真并发请求）
    router->get("/async-gate", [gate](const HttpRequest&, ResponseWriter& out) {
        auto ar = out.defer();
        if (!ar) { out.end_status(Status::internal_error, "defer failed"); return; }
        {
            std::lock_guard<std::mutex> lk(gate->mu);
            gate->armed = true;
        }
        gate->cv.notify_all();
        std::thread([gate, ar]() {
            std::unique_lock<std::mutex> lk(gate->mu);
            gate->cv.wait(lk, [&] { return gate->release; });
            lk.unlock();
            ar->set_content_type("text/plain");
            ar->write("gate-ok");
            ar->end();
        }).detach();
    });

    // 句柄不 end 也不 abort：由 async_timeout 关闭连接并触发未完成完成钩子
    router->get("/async-never", [dangling_handle](const HttpRequest&, ResponseWriter& out) {
        auto ar = out.defer();
        if (!ar) { out.end_status(Status::internal_error, "defer failed"); return; }
        *dangling_handle = ar;
    });

    // 客户端中途断开：句柄之后 end() 不应崩溃
    router->get("/async-drop", [dangling_handle](const HttpRequest&, ResponseWriter& out) {
        auto ar = out.defer();
        if (!ar) { out.end_status(Status::internal_error, "defer failed"); return; }
        *dangling_handle = ar;
    });

    router->after([&](const HttpRequest& req, const ResponseSummary& res) {
        ++after_calls;
        if (req.path == "/async-status") {
            after_status.store(res.status);
            after_bytes.store(res.body_bytes);
            status_after_seen.store(true);
        } else if (req.path == "/async-never") {
            ++timeout_after_calls;
        }
    });

    auto srv = HttpServer::create(cfg, router);
    REQUIRE(srv != nullptr);
    CHECK(!srv->start());
    const std::uint16_t port = srv->local().port();
    CHECK(port != 0);

    auto recv_to_eof = [](int fd) {
        std::string out;
        char buf[4096];
        for (;;) {
            const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
            if (n <= 0) { break; }
            out.append(buf, static_cast<std::size_t>(n));
        }
        return out;
    };

    // 1) 基础异步响应 + keep-alive 复用
    {
        const int fd = tcp_connect("127.0.0.1", port);
        REQUIRE(fd >= 0);
        const std::string r1 = tcp_roundtrip(
            fd, "GET /async HTTP/1.1\r\nHost: t\r\n\r\n");
        CHECK(r1.rfind("HTTP/1.1 200 OK", 0) == 0);
        CHECK(r1.find("async-ok") != std::string::npos);
        const std::string r2 = tcp_roundtrip(
            fd, "GET /api/ping HTTP/1.1\r\nHost: t\r\n\r\n");
        CHECK(r2.rfind("HTTP/1.1 200 OK", 0) == 0);
        CHECK(r2.find("pong") != std::string::npos);
        ::close(fd);
    }

    // 2) 状态/头/body 与 after 摘要
    {
        const int fd = tcp_connect("127.0.0.1", port);
        REQUIRE(fd >= 0);
        const std::string r = tcp_roundtrip(
            fd, "GET /async-status HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n");
        ::close(fd);
        CHECK(r.rfind("HTTP/1.1 201 Created", 0) == 0);
        CHECK(r.find("X-Async: yes") != std::string::npos);
        CHECK(r.find("created") != std::string::npos);
        for (int i = 0; i < 200 && !status_after_seen.load(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds{2});
        }
        CHECK(status_after_seen.load());
        CHECK_EQ(after_status.load(), 201);
        CHECK_EQ(after_bytes.load(), std::size_t{7});
    }

    // 3) 异步句柄接 body provider
    {
        const int fd = tcp_connect("127.0.0.1", port);
        REQUIRE(fd >= 0);
        const std::string r = tcp_roundtrip(
            fd, "GET /async-provider HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n");
        ::close(fd);
        CHECK(r.rfind("HTTP/1.1 200 OK", 0) == 0);
        CHECK(r.find("provider-ok") != std::string::npos);
    }

    // 4) async wait 不占用 io 线程：gate 释放前，另一条连接上的 ping 必须返回
    {
        gate->armed = false;
        gate->release = false;
        const int fd_gate = tcp_connect("127.0.0.1", port);
        REQUIRE(fd_gate >= 0);
        const std::string req =
            "GET /async-gate HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n";
        CHECK(::send(fd_gate, req.data(), req.size(), 0) > 0);
        {
            std::unique_lock<std::mutex> lk(gate->mu);
            gate->cv.wait_for(lk, std::chrono::milliseconds{1000},
                              [&] { return gate->armed; });
            CHECK(gate->armed);
        }
        const int fd_ping = tcp_connect("127.0.0.1", port);
        REQUIRE(fd_ping >= 0);
        const std::string pong = tcp_roundtrip(
            fd_ping, "GET /api/ping HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n");
        ::close(fd_ping);
        CHECK(pong.find("pong") != std::string::npos);

        {
            std::lock_guard<std::mutex> lk(gate->mu);
            gate->release = true;
        }
        gate->cv.notify_all();
        const std::string r = recv_to_eof(fd_gate);
        ::close(fd_gate);
        CHECK(r.rfind("HTTP/1.1 200 OK", 0) == 0);
        CHECK(r.find("gate-ok") != std::string::npos);
    }

    // 5) abort：无响应体，连接被关闭
    {
        const int before_after = after_calls.load();
        const int fd = tcp_connect("127.0.0.1", port);
        REQUIRE(fd >= 0);
        const std::string r = tcp_roundtrip(
            fd, "GET /async-abort HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n");
        ::close(fd);
        CHECK(r.find("HTTP/1.1 200") == std::string::npos);
        for (int i = 0; i < 200 && after_calls.load() == before_after; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds{2});
        }
        CHECK(after_calls.load() > before_after);
        const int mid = after_calls.load();
        std::this_thread::sleep_for(std::chrono::milliseconds{30});
        CHECK_EQ(after_calls.load(), mid);   // 完成钩子恰好一次
    }

    // 6) 客户端断开后句柄再 end 不崩溃，且不误发
    {
        const int fd = tcp_connect("127.0.0.1", port);
        REQUIRE(fd >= 0);
        const std::string req =
            "GET /async-drop HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n";
        CHECK(::send(fd, req.data(), req.size(), 0) > 0);
        for (int i = 0; i < 200 && !*dangling_handle; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds{2});
        }
        REQUIRE(*dangling_handle != nullptr);
        ::close(fd);
        std::this_thread::sleep_for(std::chrono::milliseconds{30});
        CHECK((*dangling_handle)->write("late"));
        (*dangling_handle)->end();
        (*dangling_handle)->write("after-end");
        (*dangling_handle)->end();
        dangling_handle->reset();
    }

    // 8) 同一连接 pipelining：异步响应期间下一条请求不得提前派发，完成后按序回复
    {
        const int fd = tcp_connect("127.0.0.1", port);
        REQUIRE(fd >= 0);
        const std::string reqs =
            "GET /async HTTP/1.1\r\nHost: t\r\n\r\n"
            "GET /api/ping HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n";
        CHECK(::send(fd, reqs.data(), reqs.size(), 0) > 0);
        const std::string r = recv_to_eof(fd);
        ::close(fd);
        const auto p1 = r.find("async-ok");
        const auto p2 = r.find("pong");
        CHECK(p1 != std::string::npos);
        CHECK(p2 != std::string::npos);
        CHECK(p1 != std::string::npos && p2 != std::string::npos && p1 < p2);
    }

    // 7) 超时清理：挂起不完成的异步响应在 async_timeout 后断连并触发完成钩子
    {
        const int fd = tcp_connect("127.0.0.1", port);
        REQUIRE(fd >= 0);
        const std::string req =
            "GET /async-never HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n";
        CHECK(::send(fd, req.data(), req.size(), 0) > 0);
        const std::string r = recv_to_eof(fd);
        ::close(fd);
        CHECK(r.empty() || r.find("HTTP/1.1 200") == std::string::npos);
        for (int i = 0; i < 400 && timeout_after_calls.load() == 0; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
        }
        CHECK_EQ(timeout_after_calls.load(), 1);
        dangling_handle->reset();
    }

    srv->stop();
}

#endif // !_WIN32

} // namespace

int main()
{
#if defined(_WIN32)
    // Windows 控制台默认是 GBK 代码页，源码里的中文按 UTF-8 输出会乱码
    ::SetConsoleOutputCP(CP_UTF8);
#endif
    std::printf("---- httpmech 单元测试 ----\n");

#if !defined(_WIN32)
    if (!netmech::initialize(2)) {
        std::printf("netmech initialize 失败\n");
        return 1;
    }
#endif

    struct Case {
        const char* name;
        void (*fn)();
    } cases[] = {
        {"simple GET",          test_simple_get},
        {"content-length body", test_content_length_body},
        {"chunked body",        test_chunked_body},
        {"split feed",          test_split_feed},
        {"pipelining",          test_pipelining},
        {"stream mode",         test_stream_mode},
        {"keep-alive",          test_keep_alive_semantics},
        {"limits",              test_limits},
        {"parser length validation", test_parser_length_validation},
        {"proxy headers",       test_proxy_headers},
        {"headers container",   test_headers_container},
        {"websocket accept",    test_websocket_accept},
        {"status",              test_status},
        {"static file utils",   test_static_file_utils},
#if !defined(_WIN32)
        {"body provider e2e",   test_body_provider_e2e},
        {"async response e2e",  test_async_response_e2e},
        {"static file e2e",     test_static_file_e2e},
        {"static file large e2e", test_static_file_large_e2e},
        {"server e2e",          test_server_e2e},
        {"connection close",    test_connection_close_delivery},
        {"response chunked streaming", test_response_chunked_streaming},
        {"linger_zero guard",   test_linger_zero_guard},
        {"websocket e2e",       test_websocket_e2e},
        {"connection count after protocol error", test_connection_count_after_protocol_error},
        {"ws 64-bit length msb", test_ws_64bit_length_with_msb},
        {"ws zero limits",       test_ws_zero_limits_mean_unlimited},
        {"response Connection header", test_response_connection_header_not_duplicated},
        {"ws idle timeout",     test_websocket_idle_timeout_calls_on_close},
        {"ws protocol error on_close", test_websocket_protocol_error_closes_once},
        {"http client e2e",     test_http_client_e2e},
        {"https e2e",           test_https_e2e},
        {"runtime injection",   test_runtime_injection},
        {"http client chunked", test_http_client_chunked},
        {"websocket client e2e", test_websocket_client_e2e},
        {"protocol error status codes", test_protocol_error_status_codes},
        {"ws validate_utf8",    test_ws_validate_utf8},
        {"ws app close single frame", test_ws_app_close_single_frame},
#endif
    };

    for (const auto& c : cases) {
        const int before = g_fails;
        std::printf("  [%s]\n", c.name);
        c.fn();
        std::printf("    %s\n", g_fails == before ? "ok" : "FAILED");
    }

    std::printf("\n断言: %d 通过 / %d 失败 / %d 总计\n",
                g_checks - g_fails, g_fails, g_checks);
    std::printf("结果: %s\n", g_fails == 0 ? "PASS" : "FAIL");

#if !defined(_WIN32)
    netmech::shutdown();
#endif
    return g_fails == 0 ? 0 : 1;
}
