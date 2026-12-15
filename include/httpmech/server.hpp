// =============================================================================
//  httpmech - 服务端
// =============================================================================
//  文件    : httpmech/server.hpp
//  用途    : HttpServer —— 在 netmech 的 listen 之上，把每个连接包装成
//            "解析请求 → 回调应用 → 写响应 → 复用或关闭"。
//  依赖    : 标准库 + 本库 parser。**公共头不引 netmech** —— 需要共享同一份
//            io 池时才用 create_with_mechanism()，那时由调用方自己引 netmech 头。
//  编码    : UTF-8
//
//  ★ 定位：只做协议，不做框架
//    没有路由表、没有中间件、没有静态文件服务、没有模板。`on_request` 拿到的
//    是原始 path/query/headers/body，应用自己 if-else 或接自己的路由表。
//    理由：这些"框架功能"每加一个都要跟着一套配置与生命周期约定，
//    而通信管理机的 HTTP 面通常就十几个接口 —— 加框架的收益远小于复杂度。
//
//  ★ 线程模型
//    回调在**该连接所属的 io 线程**上串行执行（继承 netmech 的
//    "1 io_context = 1 线程"）。同一连接绝不会并发进 on_request；
//    不同连接可能并发，共享状态请自行加锁。
//    回调里**不要阻塞**：耗时活儿请把数据拷出来丢到业务线程。
// =============================================================================
#pragma once

#include "httpmech/export.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <httpmech/common.hpp>
#include <httpmech/response_body.hpp>
#include <httpmech/endpoint.hpp>
#include <httpmech/headers.hpp>
#include <httpmech/message.hpp>
#include <httpmech/parser.hpp>
#include <httpmech/span.hpp>
#include <httpmech/websocket.hpp>

namespace netmech {
class Mechanism;      // 前向声明：仅 create_with_mechanism() 用到，不需要它的头
class Runtime;        // 前向声明：ServerConfig::runtime
struct TlsConfig;     // 前向声明：ServerConfig::tls（构造它需 <netmech/tls.hpp>）
} // namespace netmech

namespace httpmech {

class HttpServer;
class Router;
class AsyncResponse;
struct ResponseSummary;
namespace detail {
class ServerSession;   ///< 内部：一条连接，见 src/server.cpp
} // namespace detail

// =============================================================================
//  响应写入器
// =============================================================================

/// 应用填响应用的句柄。**只有 `on_request` / `on_body_end` 的回调期间有效**，
/// 别存下来跨回调用；需要跨线程/跨回调完成响应时，在回调内调用 `defer()`
/// 取得 `AsyncResponse` 句柄（可安全地移交给业务线程）。
///
/// @par 必须 `end()`
/// 每次进入 `on_request` 都必须以 `end()` 结束。没调用 `end()` 就返回，
/// 库会补一个 `500`（并在日志里记一条 `Errc::response_incomplete`）——
/// 这是兜底，不是允许。
///
/// @par 大响应
/// `write()` 的字节先攒在内存里，攒够 `ServerConfig::max_buffered_response`
/// 就自动切成 `Transfer-Encoding: chunked` 流式发出。**应用代码不变**：
/// 一直 `write()` 然后 `end()` 即可。
class HTTPMECH_API ResponseWriter {
public:
    ResponseWriter(const ResponseWriter&)            = delete;
    ResponseWriter& operator=(const ResponseWriter&) = delete;

    // --- 状态行 ---

    /// 设定状态码。重复调用以最后一次为准（已发头则失败，见 `headers_sent()`）。
    void set_status(Status s, std::string_view reason = {});

    /// 用原始数字设状态码（`Status` 枚举没覆盖的码走这个）。
    void set_status(std::uint16_t code, std::string_view reason = {});

    // --- 头部 ---

    /// 覆盖同名头部。
    void set_header(std::string_view name, std::string_view value);

    /// 追加同名头部（`Set-Cookie` 就得多条）。
    void add_header(std::string_view name, std::string_view value);

    /// 便捷：`set_header("Content-Type", v)`。
    void set_content_type(std::string_view v) { set_header("Content-Type", v); }

    // --- 消息体 ---

    /// 追加 body。返回 false 表示连接已不可写（对端断开 / 已 abort）。
    ///
    /// @note 0 字节也是合法的（`204` / `304` 就是空体）。
    bool write(span<const std::uint8_t> data);

    /// 便捷重载：文本 body。
    bool write(std::string_view text);

    /// 结束本次响应并发送。
    void end();

    /// 便捷：写 body + 结束。
    void end(span<const std::uint8_t> body) { if (!body.empty()) write(body); end(); }

    /// 便捷：`404 Not Found` + 一行文本。
    void end_status(Status s, std::string_view text = {});

    /// 注册一个**分块提供**的响应体（大文件 / 大 JSON / 日志流共用）。
    ///
    /// 与 `write()` 的区别：`write()` 把数据攒进内存，超过
    /// `ServerConfig::max_buffered_response` 自动切 chunked；
    /// `set_body_provider()` 从一开始就不整块缓冲，由写完成回调逐块驱动
    /// provider，内存占用与文件大小无关，且带发送队列背压。
    ///
    /// @param spec.length > 0 时按 Content-Length 定帧（推荐：静态文件、
    ///        206 单段响应）；== 0 时走 chunked，provider 需调 `done()`。
    /// @note 调用后仍须 `end()` 收尾；所有响应头必须在此之前设完。
    ///       同一响应里不要与 `write()` 混用。
    void set_body_provider(BodyProviderSpec spec);

    /// 头部是否已经发出（`write()` 超过缓冲上限、进入 chunked 之后为 true）。
    [[nodiscard]] bool headers_sent() const noexcept;

    /// 升级为 WebSocket。
    ///
    /// 由路由自己判断"这是不是升级请求"，然后调本函数。库会：
    ///   1. 校验 `Upgrade` / `Sec-WebSocket-Key` / `Sec-WebSocket-Version`
    ///   2. 回 `101 Switching Protocols`
    ///   3. 之后该连接不再走 HTTP 解析，改由 `handlers` 驱动
    ///
    /// @param[in] handlers 三条回调（open / message / close）。
    /// @param[in] cfg      WS 参数；**传 nullptr 表示用 `ServerConfig::websocket`**。
    /// @return true  已接受：`101` 已发出，连接进入 WS 模式，`on_open` 已回调；
    ///         false 不是合法的升级请求（或已发过响应），**调用方应自己写 400**。
    ///
    /// @warning 调用本函数后不要再写任何 HTTP 响应 —— `end()` 会被忽略。
    bool upgrade_websocket(WebSocketHandlers handlers,
                           const WebSocketConfig* cfg = nullptr);

    /// 是否已经升级为 WebSocket。
    [[nodiscard]] bool upgraded() const noexcept;

    /// 当前设定的状态码（after 钩子里记访问日志用）。
    [[nodiscard]] std::uint16_t status_code() const noexcept;

    /// 已投递的 body 字节数（**累计值**：切 chunked 或走 body provider 之后
    /// 也准确，`after` 钩子的 `ResponseSummary::body_bytes` 取的就是它）。
    [[nodiscard]] std::size_t body_bytes() const noexcept;

    /// 直接断连，不发响应。用于"这个连接我不想再理了"。
    void abort() noexcept;

    /// 把本次响应转为**异步完成**，返回跨线程可用的响应句柄。
    ///
    /// @par 语义
    ///  - 仅可在 `on_request()` / `on_body_end()` 回调内调用；同一请求只能调用一次。
    ///  - 调用后本次回调返回时，库不会自动发送响应、不会补 500、不会复位连接；
    ///    同时暂停读取下一条请求（HTTP/1.1 pipelining 不会把下一条请求提前派发）。
    ///  - 调用方必须通过返回的 `AsyncResponse` 在任意线程调用 `end()` 或
    ///    `abort()`；句柄析构时若仍未完成会自动 `abort()`（关闭连接，避免连接悬挂）。
    ///  - `defer()` 之后原 `ResponseWriter` 的 set_*/write/end/abort 全部忽略，
    ///    请只使用返回的句柄。`defer()` 之前已设置的 status/header/body/provider
    ///    会带入异步句柄。
    ///  - 失败（已 end/abort/升级、已有挂起响应、非允许回调阶段）返回 `nullptr`。
    ///
    /// @note 等待时长受 `ServerConfig::async_timeout` 限制；超时连接会被关闭，
    ///       并触发一次未完成（ok=false）的完成钩子。
    [[nodiscard]] std::shared_ptr<AsyncResponse> defer();

private:
    friend class HttpServer;
    friend class Router;               ///< 注册 after 钩子的完成回调
    friend class detail::ServerSession;
    struct Impl;

    /// 供 Router 注册：响应**完全结束**时由库回调一次（同步响应也在
    /// finish_writer 末尾触发，所以 after 的时机对现有代码几乎不变）。
    /// 异步响应下必须走这里，否则 status / body_bytes / elapsed 会失真。
    void set_completion_hook_(std::function<void(const ResponseSummary&)> cb);

    explicit ResponseWriter(Impl* impl) noexcept : m_impl(impl) {}
    Impl* m_impl = nullptr;
};

// =============================================================================
//  异步响应句柄（业务线程完成响应）
// =============================================================================

/// 由 `ResponseWriter::defer()` 返回的异步响应句柄。
///
/// @par 线程
///  所有方法可在任意线程调用（内部互斥保护影子状态）；`end()` / `abort()`
///  通过 `netmech::Conn::post()` 编组回连接 io 线程完成发送/关闭，
///  不会在业务线程碰连接状态。
///
/// @par 语义
///  - `set_status/set_header/add_header/write` 在 `end()` 前调用；`end()`
///    之后修改被忽略。
///  - `set_body_provider()` 可把已有的异步响应体通道接到异步句柄上：
///    `end()` 时响应头与 provider 在 io 线程启动，支持大响应/流式输出。
///  - `end()` 只提交一次；`abort()` 立即放弃响应并关闭连接。
///  - `valid()` 表示句柄仍可写（尚未 `end/abort/取消`）；`done()` 表示已提交或已取消。
///  - `status_code()` / `body_bytes()` 返回影子状态（提交后的统计以
///    `ResponseSummary` 为准）。
class HTTPMECH_API AsyncResponse {
public:
    AsyncResponse(const AsyncResponse&)            = delete;
    AsyncResponse& operator=(const AsyncResponse&) = delete;

    /// 未 `end()`/`abort()` 就析构时自动 abort（关闭连接），防止连接悬挂。
    ~AsyncResponse();

    void set_status(Status s, std::string_view reason = {});
    void set_status(std::uint16_t code, std::string_view reason = {});

    void set_header(std::string_view name, std::string_view value);
    void add_header(std::string_view name, std::string_view value);
    void set_content_type(std::string_view v) { set_header("Content-Type", v); }

    /// 写入缓冲 body；已 end/abort/取消或已设置 body provider 时返回 false。
    bool write(span<const std::uint8_t> data);
    bool write(std::string_view text);

    /// 设置异步响应体提供者（须在 end() 前、且尚未 write()）。
    void set_body_provider(BodyProviderSpec spec);

    /// 提交响应：内部投递到连接 io 线程发送。
    void end();
    void end_status(Status s, std::string_view text = {});

    /// 放弃响应并关闭连接（幂等，不抛异常）。
    void abort() noexcept;

    [[nodiscard]] bool valid() const noexcept;
    [[nodiscard]] bool done() const noexcept;
    /// 已调用 end() 后为 true（逻辑提交；实际写线路在 io 线程完成）。
    [[nodiscard]] bool headers_sent() const noexcept;
    [[nodiscard]] std::uint16_t status_code() const noexcept;
    [[nodiscard]] std::size_t body_bytes() const noexcept;

private:
    friend class ResponseWriter;
    friend class detail::ServerSession;
    struct Impl;
    explicit AsyncResponse(std::shared_ptr<Impl> impl) noexcept;

    std::shared_ptr<Impl> m_impl;
};

// =============================================================================
//  响应摘要
// =============================================================================

/// 一次响应的结果摘要，交给 `after` 钩子（记访问/操作日志用）。
///
/// @note 这里刻意**不是**完整的 `HttpResponse`：`after` 在响应已经写出、
///       视图可能已失效之后才调用，能可靠给出的是这几个标量。
///       需要更多信息（URL、token、用户）请走 `HttpRequest::user`。
struct ResponseSummary {
    std::uint16_t status      = 0;      ///< 实际发出的状态码（兜底的 500 也算）
    std::size_t   body_bytes  = 0;      ///< 写入的 body 字节数
    bool          upgraded    = false;  ///< 是否升级成了 WebSocket（此时 status = 101）
    bool          keep_alive  = false;  ///< 这个连接是否被复用
    std::chrono::milliseconds elapsed{0};   ///< 从收到请求头到响应写完
};

// =============================================================================
//  应用回调
// =============================================================================

/// 业务侧实现本接口，交给 `HttpServer::create()`。
///
/// @par 生命周期
/// server 用 `std::shared_ptr` 持有，直到 `stop()` 之后连接全部回收。
///
/// @par 两种模式实现哪个
/// - `BodyMode::aggregate`（默认）：只实现 `on_request`，body 已完整。
/// - `BodyMode::stream`：实现 `on_headers` / `on_body_data` / `on_body_end`，
///   **不要**再在 `on_headers` 里写响应 —— 响应应在 `on_body_end` 里写。
class HTTPMECH_API RequestHandler {
public:
    virtual ~RequestHandler() = default;

    /// 一条请求处理完毕（聚合模式）。
    ///
    /// @param[in,out] req 请求视图，回调返回后失效。
    ///                    传**非 const 引用**是为了让处理器能挂
    ///                    `req.user`（见 `HttpRequest::user`），其它字段
    ///                    视同只读。
    /// @param[in]     out 响应写入器，**必须** 以 `out.end()` 结束（或调用
    ///                    `out.defer()` 移交异步完成，之后回调应立即返回）。
    /// @note 需要在业务线程池里完成响应时：在回调内 `auto ar = out.defer();`
    ///       把 `ar` 交给业务线程，回调直接返回；业务线程通过 `ar->write/end`
    ///       完成响应。io 线程不会被阻塞。
    /// @param[in]     out 响应写入器，**必须** 以 `out.end()` 结束。
    virtual void on_request(HttpRequest& req, ResponseWriter& out) = 0;

    // --- 以下是流式模式的可选实现（聚合模式下不会被调用）---

    /// 头部已就绪，body 还没来。
    ///
    /// @return true  继续接收 body（会依次来 `on_body_data`）；
    ///         false 立刻回 `413 Payload Too Large` 并断开（省带宽的拒收）。
    virtual bool on_headers(HttpRequest& req, ResponseWriter& out)
    {
        (void)req; (void)out;
        return true;
    }

    /// 一块 body。`data` 指向解析器缓冲，返回即失效，要留请拷。
    virtual void on_body_data(HttpRequest& req, span<const std::uint8_t> data)
    {
        (void)req; (void)data;
    }

    /// body 收完，在这里写响应（必须有 `out.end()`）。
    virtual void on_body_end(HttpRequest& req, ResponseWriter& out)
    {
        (void)req; (void)out;
    }

    /// 协议错误。库已决定**关闭该连接**，这里只用于记录/计数。
    ///
    /// @param[in] req 出错时的请求（可能只解析出一半，字段可能为空）。
    virtual void on_protocol_error(const HttpRequest& req, std::error_code ec)
    {
        (void)req; (void)ec;
    }
};

// =============================================================================
//  服务端
// =============================================================================

struct ServerConfig {
    /// 监听地址。端口 0 表示由系统分配，起来后用 `local()` 取实际端口。
    Endpoint local{"0.0.0.0", 0};

    Limits            limits{};
    Parser::BodyMode  body_mode = Parser::BodyMode::aggregate;

    /// keep-alive 空闲超时：连接上没有请求在途、且这么久没新数据就关。
    std::chrono::milliseconds idle_timeout{60'000};

    /// 从连接建立到"请求头收完"的超时。防 slowloris（一点点发头耗住连接）。
    std::chrono::milliseconds header_timeout{10'000};

    /// 流式 body 接收期间，两次收到数据的最大间隔。
    std::chrono::milliseconds body_idle_timeout{30'000};

    /// 单连接最多处理多少个请求（默认 1000）。达到后优雅关闭（回完最后一个
    /// 响应、发 `Connection: close`）。防止长连接永久占用资源。
    std::size_t max_requests_per_connection = 1000;

    /// 注入 netmech 的 io 运行时（`netmech/runtime.hpp`）。
    /// 空 = 进程级默认运行时；非空 = 本 server 的 accept/连接都跑在该 Runtime 上。
    /// @note 本头只前向声明；创建 Runtime 需包含 `<netmech/runtime.hpp>`。
    std::shared_ptr<netmech::Runtime> runtime;

    /// 响应在内存里攒多少字节之后转 chunked 流式（默认 64 KiB）。
    std::size_t max_buffered_response = 64 * 1024;

    /// listen 的 backlog。
    std::uint32_t backlog = 128;

    /// 写进 `Server:` 响应头的值。空字符串表示不写这个头。
    std::string server_name = "httpmech";

    /// 是否在每个响应里写 `Date:`。需要精确时间时必须开（HTTP/1.1 建议）。
    bool emit_date = true;

    /// WebSocket 参数（`upgrade_websocket()` 未显式给 cfg 时用这份）。
    WebSocketConfig websocket{};

    /// 是否允许底层 Mechanism 启用 `Config::linger_zero`。
    ///
    /// **默认不允许**：`linger_zero = true` 会把 socket 的 SO_LINGER 设成
    /// `{1, 0}`，`close()` 立刻发 RST 并**丢掉还没进内核的数据**。HTTP 的
    /// `Connection: close` 恰恰是"写完响应立刻关"，于是最后一包被丢，
    /// 客户端拿不到响应 —— 而且没有任何错误信号，只能靠抓包发现。
    ///
    /// @note 不设 SO_LINGER（netmech 的默认）时是正常四次挥手，数据保证送达。
    ///       确实需要 RST 快速回收端口时把它置 true，并自行承担丢应答的风险。
    bool allow_linger_zero = false;

    /// 受信任的反向代理地址。**只有来自这些地址的连接**，`X-Real-IP` /
    /// `X-Forwarded-*` / `X-AGENT-SSL` 才会被采信，否则视为普通客户端伪造的头。
    ///
    /// 支持两种写法：`"127.0.0.1"`（精确）与 IPv4 前缀 `"10.0.0.0/8"`。
    ///
    /// @note 默认 `{"127.0.0.1"}` —— 贴合"nginx 与进程同机"这个实际部署形态，
    ///       使 `real_ip()` 开箱即用。若要更严格（例如 nginx 在另一台机器上、
    ///       或压根没有代理），显式改成对应的代理地址，或置空表示**完全不采信**。
    std::vector<std::string> trusted_proxies{"127.0.0.1"};

    /// 单连接发送队列的字节上限（0 = 不限制）。异步响应体用它做背压判据：
    /// 在途字节达到上限就暂停取下一块，避免慢客户端把内存吃光。
    /// 启动时传给 `netmech::Conn::set_send_queue_limit()`。
    /// @note **追加在结构体末尾**：`ServerConfig` 是安装出去的公开结构体，
    ///       这属于 ABI 变更，SHARED 构建的使用方需重新编译。
    std::size_t max_send_queue_bytes = 2 * 1024 * 1024;

    /// 非空 ⇒ 本 server 只接受 **TLS** 连接（进程内终结，v0.91）。
    ///
    /// @par 怎么构造
    /// @code
    ///   #include <netmech/tls.hpp>          // 本头只前向声明，构造时要引这个
    ///   auto tls = std::make_shared<netmech::TlsConfig>();
    ///   tls->cert_chain_file  = "server.crt";
    ///   tls->private_key_file = "server.key";
    ///   cfg.tls = tls;
    /// @endcode
    ///
    /// @note 用 `shared_ptr<const T>` 而不是 `optional<T>`：这样公共头不必
    ///       include netmech（同 `runtime` 的做法），没装 netmech 头的使用者
    ///       也不受影响。
    /// @note **ALPN 由本库强制设为 `{"http/1.1"}`**：httpmech 只讲 HTTP/1.1，
    ///       若协商出 `h2`，后续字节流会被 h1 解析器当成垃圾 —— 与其让使用者
    ///       配错，不如直接覆盖（TLS 之外的能力请交给 h2mech）。
    /// @note 明文与 TLS **不能**在同一个 `HttpServer` 上共存；需要两者并存时
    ///       起两个 server（`local` 用不同端口，或一个 80 一个 443）。
    std::shared_ptr<const netmech::TlsConfig> tls;

    /// 异步响应（`ResponseWriter::defer()`）从挂起到 `end()` / `abort()` 的
    /// 最长等待时间，默认 60s。<=0 表示不做超时清理（不推荐）。
    /// @note 追加在结构体末尾（ABI 变更，SHARED 使用方需重编）。
    std::chrono::milliseconds async_timeout{60'000};
};

/// HTTP/1.1 服务端。
///
/// @par 用法
/// @code
/// auto mech = netmech::Mechanism::create();
/// auto srv  = httpmech::HttpServer::create(mech, cfg, std::make_shared<MyHandler>());
/// if (auto ec = srv->start()) { ... }
/// // ... 进程运行中 ...
/// srv->stop();
/// @endcode
///
/// @par 生命周期
/// 通过 `create()` 得到 shared_ptr。`stop()` 之后 server 仍存活，
/// 但不再接受新连接，既有连接在回调返回后被关闭。
class HTTPMECH_API HttpServer : public std::enable_shared_from_this<HttpServer> {
public:
    struct Impl;   ///< 内部实现（不透明，定义在 src/server.cpp）

    /// 创建（不监听）。**自己建内部 io 运行时**，调用方不需要认识 netmech。
    ///
    /// @param[in] cfg     服务端配置。
    /// @param[in] handler 业务回调；server 持有 shared_ptr。
    ///                    **不能为空**，为空时返回 nullptr。
    static std::shared_ptr<HttpServer> create(ServerConfig                    cfg,
                                              std::shared_ptr<RequestHandler> handler);

    /// 创建并**复用外部 io 运行时**（一个进程里多个库想共用一份线程池时用）。
    ///
    /// @param[in] mech netmech 的 Mechanism；调用方自己 #include <netmech/mechanism.hpp>
    ///                 把它的 shared_ptr 传进来。生命周期由本库共享持有。
    /// @note 公共头只对 `netmech::Mechanism` 做**前向声明**，所以不用 netmech
    ///       的头也能编译、链接本库；只有走这个重载时才需要。
    static std::shared_ptr<HttpServer> create_with_mechanism(
        std::shared_ptr<netmech::Mechanism> mech,
        ServerConfig                        cfg,
        std::shared_ptr<RequestHandler>     handler);

    ~HttpServer();

    HttpServer(const HttpServer&)            = delete;
    HttpServer& operator=(const HttpServer&) = delete;

    /// 开始监听。重复调用返回 `Errc::already_started`。
    [[nodiscard]] std::error_code start();

    /// 停止监听并关闭所有连接。幂等，可在任意线程调用。
    ///
    /// @warning 不要在本 server 的回调里调用（会把当前连接也关掉）。
    ///
    /// @note 只影响本 server：内部调 `Mechanism::unlisten()` 停掉自己的监听器，
    ///       再关闭本 server 建立的连接。同一个 Mechanism 上的其它 server 不受影响。
    void stop() noexcept;

    /// 实际监听地址（`cfg.local.port == 0` 时能拿到系统分配的端口）。
    ///
    /// @note `start()` 之前返回 `cfg.local`。
    [[nodiscard]] Endpoint local() const;

    [[nodiscard]] bool        running() const noexcept;
    [[nodiscard]] std::size_t connection_count() const noexcept;

    /// 累计处理过的请求数 / 协议错误数（监控用）。
    [[nodiscard]] std::uint64_t requests_total() const noexcept;
    [[nodiscard]] std::uint64_t protocol_errors_total() const noexcept;

private:
    HttpServer();

    std::shared_ptr<Impl> m_impl;

    friend struct Impl;
};

} // namespace httpmech
