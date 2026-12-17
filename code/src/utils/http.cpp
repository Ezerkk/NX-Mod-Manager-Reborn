/**
 * http - HTTP/HTTPS 网络请求工具实现
 */

#include "utils/http.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <condition_variable>
#include <cstdlib>
#include <curl/curl.h>
#include <mbedtls/ssl.h>
#include <mutex>
#include <string>
#include <switch.h>
#include <utility>
#include <vector>

namespace http {

// ── 连接复用（堆管理 CURL* 连接池，彻底避免 Switch pthread 退出时 thread_local 析构未执行引发的悬空指针崩溃）──

static constexpr size_t MAX_IDLE_CURL_HANDLES = 2; // Cap pooled handles (2 * MAXCONNECTS=2 = max 4 idle BSD sockets)

static CURLSH* g_share = nullptr;
static std::mutex g_shareMutex[CURL_LOCK_DATA_LAST];

static void shareLock(CURL* /*handle*/, curl_lock_data data, curl_lock_access /*access*/, void* /*userptr*/) {
    g_shareMutex[data].lock();
}

static void shareUnlock(CURL* /*handle*/, curl_lock_data data, void* /*userptr*/) {
    g_shareMutex[data].unlock();
}

static std::mutex g_httpMutex;
static std::condition_variable g_activeCv;
static std::vector<CURL*> g_idleHandles;
static int g_activeRequests = 0;
static bool g_initialized = false;
static bool g_suspended = false;
static std::atomic<bool> g_abortAll{false};

/** @brief 创建 libcurl share handle，仅安全共享 DNS 缓存（不跨线程共享 SSL session，避免长时间运行 TLS 会话过期竞态崩溃） */
static void createShare() {
    if (g_share) return;

    g_share = curl_share_init();
    if (!g_share) return;

    curl_share_setopt(g_share, CURLSHOPT_SHARE, CURL_LOCK_DATA_DNS);
    curl_share_setopt(g_share, CURLSHOPT_LOCKFUNC, shareLock);
    curl_share_setopt(g_share, CURLSHOPT_UNLOCKFUNC, shareUnlock);
}

/** @brief 清理 libcurl share handle */
static void cleanupShare() {
    if (!g_share) return;
    curl_share_cleanup(g_share);
    g_share = nullptr;
}

/** @brief 清理空闲连接池中的所有 CURL* handle（必须在 cleanupShare() 之前调用） */
static void cleanupIdleHandlesLocked() {
    for (CURL* h : g_idleHandles) {
        if (h) curl_easy_cleanup(h);
    }
    g_idleHandles.clear();
}

/** @brief RAII guard tracking in-flight HTTP requests and borrowing/returning heap-owned CURL handles */
struct ActiveRequestGuard {
    CURL* handle = nullptr;
    bool pooled = true;

    explicit ActiveRequestGuard(bool usePool) : pooled(usePool) {
        {
            std::lock_guard lock(g_httpMutex);
            if (g_suspended || !g_initialized) return;
            ++g_activeRequests;
            if (pooled && !g_idleHandles.empty()) {
                handle = g_idleHandles.back();
                g_idleHandles.pop_back();
            }
        }
        if (!handle) {
            handle = curl_easy_init();
            if (!handle) {
                std::lock_guard lock(g_httpMutex);
                --g_activeRequests;
                if (g_activeRequests == 0) g_activeCv.notify_all();
            }
        }
    }

    ~ActiveRequestGuard() {
        if (!handle) return;
        // Clear options (including CURLOPT_SHARE and per-request pointers) while keeping live connections reusable
        curl_easy_reset(handle);

        CURL* toDestroy = nullptr;
        {
            std::lock_guard lock(g_httpMutex);
            if (pooled && !g_suspended && g_initialized && g_idleHandles.size() < MAX_IDLE_CURL_HANDLES) {
                g_idleHandles.push_back(handle);
            } else {
                toDestroy = handle;
            }
            --g_activeRequests;
            if (g_activeRequests == 0) g_activeCv.notify_all();
        }
        if (toDestroy) {
            curl_easy_cleanup(toDestroy);
        }
    }

    ActiveRequestGuard(const ActiveRequestGuard&) = delete;
    ActiveRequestGuard& operator=(const ActiveRequestGuard&) = delete;
};

// ── 初始化与清理 ──────────────────────────────────────────

void initSocketPool() {
    // Configure BSD sockets according to memory mode (Full-RAM vs Applet Mode)
    socketExit();
    SocketInitConfig cfg = *(socketGetDefaultInitConfig());
    AppletType at = appletGetAppletType();
    bool fullRam = (at == AppletType_Application || at == AppletType_SystemApplication);
    if (fullRam) {
        cfg.tcp_rx_buf_max_size = 256 * 1024;
        cfg.num_bsd_sessions    = 16;
        cfg.sb_efficiency       = 4;
    } else {
        // Enough BSD sessions for 3-hop CDN redirects + parallel API/thumbnail loads in Applet Mode
        cfg.tcp_rx_buf_max_size = 128 * 1024;
        cfg.num_bsd_sessions    = 12;
        cfg.sb_efficiency       = 2;
    }
    socketInitialize(&cfg);
}

void init() {
    initSocketPool();

    curl_global_init(CURL_GLOBAL_DEFAULT);

    std::lock_guard lock(g_httpMutex);
    g_abortAll.store(false, std::memory_order_relaxed);
    g_initialized = true;
    g_suspended = false;
    createShare();
}

void cancelAll() {
    g_abortAll.store(true, std::memory_order_relaxed);
}

void cleanup() {
    g_abortAll.store(true, std::memory_order_relaxed);
    bool doGlobalCleanup = false;
    {
        std::unique_lock lock(g_httpMutex);
        if (g_initialized) {
            g_suspended = true;
            g_activeCv.wait(lock, [] { return g_activeRequests == 0; });

            // Always clean all easy handles BEFORE cleaning the shared DNS handle
            cleanupIdleHandlesLocked();
            cleanupShare();
            g_initialized = false;
            doGlobalCleanup = true;
        }
    }
    if (doGlobalCleanup) {
        curl_global_cleanup();
    }
}

void suspend() {
    std::unique_lock lock(g_httpMutex);
    g_suspended = true;
    g_activeCv.wait(lock, [] { return g_activeRequests == 0; });

    // easy handle 必须先于 share 清理，因为 handle 上可能曾挂载 CURLOPT_SHARE。
    cleanupIdleHandlesLocked();
    cleanupShare();
}

void resume() {
    std::lock_guard lock(g_httpMutex);
    if (!g_initialized) return;
    createShare();
    g_suspended = false;
}

std::string escape(const std::string& value) {
    std::string encoded;

    char* out = curl_escape(value.c_str(), static_cast<int>(value.size()));
    if (out) {
        encoded = out;
        curl_free(out);
    }
    return encoded;
}

// ── 内部回调 ──────────────────────────────────────────

constexpr size_t MAX_MEMORY_RESPONSE_BYTES = 16 * 1024 * 1024; // 16 MB hard cap to prevent Switch OOM

struct MemoryWriteState {
    std::vector<uint8_t>* buf;
    long* statusCode;
};

/** @brief libcurl 数据回调：把响应体追加到内存 buffer（带安全上限，自动忽略 3xx 重定向页体） */
static size_t writeMemoryCallback(void* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* state = static_cast<MemoryWriteState*>(userdata);
    auto bytes = size * nmemb;
    if (state->statusCode && *state->statusCode >= 300 && *state->statusCode < 400) {
        return bytes; // Ignore redirect HTML bodies
    }
    auto* buf = state->buf;
    if (bytes > MAX_MEMORY_RESPONSE_BYTES || buf->size() + bytes > MAX_MEMORY_RESPONSE_BYTES) {
        return 0; // Abort transfer cleanly instead of exhausting Switch RAM
    }
    buf->insert(buf->end(), (uint8_t*)ptr, (uint8_t*)ptr + bytes);
    return bytes;
}

struct StreamData {
    const std::function<bool(const uint8_t* data, size_t size)>* callback = nullptr; // 流式数据回调
    const std::function<bool(long statusCode, const uint8_t* data, size_t size)>* statusCallback = nullptr;
    long* statusCode = nullptr;
};

/** @brief libcurl 数据回调：把响应体按块交给调用方（自动忽略 3xx 重定向页体） */
static size_t writeStreamCallback(void* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* data = static_cast<StreamData*>(userdata);
    auto bytes = size * nmemb;
    long sc = data->statusCode ? *data->statusCode : 0;
    if (sc >= 300 && sc < 400) return bytes; // Never write 301/302 redirect HTML into downloaded archive
    if (data->statusCallback && *data->statusCallback) {
        return (*data->statusCallback)(sc, static_cast<uint8_t*>(ptr), bytes) ? bytes : 0;
    }
    if (!data->callback || !*data->callback) return bytes;
    return (*data->callback)(static_cast<uint8_t*>(ptr), bytes) ? bytes : 0;
}

/** @brief 去掉响应头 value 两端空白和换行 */
static std::string trimHeaderValue(std::string value) {
    while (!value.empty() && (value.back() == '\r' || value.back() == '\n' || std::isspace(static_cast<unsigned char>(value.back())))) {
        value.pop_back();
    }

    size_t begin = 0;
    while (begin < value.size() && std::isspace(static_cast<unsigned char>(value[begin]))) {
        begin++;
    }

    if (begin > 0) value.erase(0, begin);
    return value;
}

/** @brief 将响应头 name 转成小写，便于上层按固定 key 查找 */
static std::string lowerHeaderName(std::string name) {
    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return name;
}

struct HeaderState {
    std::vector<Header>* headers;
    long* statusCode;
};

/** @brief libcurl 响应头回调：保存最终响应的 headers 与实时 HTTP 状态码 */
static size_t headerCallback(void* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* state = static_cast<HeaderState*>(userdata);
    auto bytes = size * nmemb;
    std::string line(static_cast<char*>(ptr), bytes);

    if (line.rfind("HTTP/", 0) == 0) {
        state->headers->clear(); // 重定向时只保留最后一次响应头
        if (state->statusCode) {
            auto sp = line.find(' ');
            if (sp != std::string::npos) {
                *state->statusCode = std::strtol(line.c_str() + sp + 1, nullptr, 10);
            } else {
                *state->statusCode = 0;
            }
        }
        return bytes;
    }

    auto colon = line.find(':');
    if (colon == std::string::npos) return bytes;

    Header header;
    header.name = lowerHeaderName(line.substr(0, colon));
    header.value = trimHeaderValue(line.substr(colon + 1));
    if (!header.name.empty()) state->headers->push_back(std::move(header));

    return bytes;
}

struct ProgressData {
    const std::function<bool(size_t total, size_t now)>* callback; // 进度回调
    std::stop_token* token;                                       // 取消令牌
};

/** @brief libcurl 进度回调：报告进度并处理取消 */
static int progressCallback(void* userdata, curl_off_t dltotal, curl_off_t dlnow, curl_off_t /*ultotal*/, curl_off_t /*ulnow*/) {
    if (g_abortAll.load(std::memory_order_relaxed)) return 1;
    auto* data = static_cast<ProgressData*>(userdata);
    if (data->token && data->token->stop_requested()) return 1;  // stop_token 取消
    if (data->callback && *data->callback) {
        bool cont = (*data->callback)(static_cast<size_t>(dltotal), static_cast<size_t>(dlnow));
        return cont ? 0 : 1;  // 返回非 0 中断传输
    }
    return 0;
}

// ── TLS RNG thread safety ────────────────────────────────────────────────────
// devkitPro's curl 8.x (mbedTLS 3.6 backend) seeds ONE global CTR_DRBG with prediction resistance and hands it to
// every TLS connection, while mbedTLS is built without MBEDTLS_THREADING_C. Two handshakes on different threads
// (e.g. several screenshots loading in parallel) reseed it concurrently and corrupt its SHA-512 entropy accumulator:
// Data Abort inside mbedtls_sha512_update <- mbedtls_entropy_func <- mbedtls_ssl_write_client_hello.
// Fix: give each connection a mutex-guarded RNG backed by the kernel CSPRNG (libnx randomGet), and cap TLS at 1.2 so
// key exchange uses that RNG instead of PSA's global (equally unlocked) DRBG that TLS 1.3 key shares go through.
static std::mutex g_tlsRngMutex;

static int threadSafeTlsRandom(void* /*ctx*/, unsigned char* out, size_t len) {
    std::lock_guard lock(g_tlsRngMutex);
    randomGet(out, len);
    return 0;
}

static CURLcode sslCtxCallback(CURL* /*curl*/, void* sslctx, void* /*userptr*/) {
    mbedtls_ssl_conf_rng(static_cast<mbedtls_ssl_config*>(sslctx), threadSafeTlsRandom, nullptr);
    return CURLE_OK;
}

/** @brief libcurl 取消回调：检测到 stop_token 取消即中断传输 */
static int cancelCallback(void* userdata, curl_off_t /*dltotal*/, curl_off_t /*dlnow*/, curl_off_t /*ultotal*/, curl_off_t /*ulnow*/) {
    if (g_abortAll.load(std::memory_order_relaxed)) return 1;
    auto* token = static_cast<std::stop_token*>(userdata);
    return (token && token->stop_requested()) ? 1 : 0;
}

// ── 内部实现 ──────────────────────────────────────────

/** @brief 设置所有请求共享的 curl 传输参数 */
static void setCommonOptions(CURL* curl, std::stop_token* token, bool isMemoryRequest, bool freshConnect) {
    // 仅共享 DNS 缓存，限制连接池数量与存活时间，防止 Switch BSD socket 耗尽或复用失效连接。
    if (g_share) curl_easy_setopt(curl, CURLOPT_SHARE, g_share);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);                       // 多线程必须关闭 SIGALRM 信号
    curl_easy_setopt(curl, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);        // 强制 IPv4，避免 Switch AAAA/IPv6 查询卡顿
    curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1); // Avoid Switch Cloudflare HTTP/2 stream drops
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "NX-Mod-Manager-Reborn/" APP_VERSION);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);                  // 自动跟随重定向
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);                  // 跳过 SSL 证书验证
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);                  // 跳过主机名验证
    curl_easy_setopt(curl, CURLOPT_SSL_CTX_FUNCTION, sslCtxCallback);     // thread-safe RNG per TLS connection
    curl_easy_setopt(curl, CURLOPT_SSLVERSION, static_cast<long>(CURL_SSLVERSION_TLSv1_2 | CURL_SSLVERSION_MAX_TLSv1_2));
    if (isMemoryRequest) {
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 12L);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 45L);
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 512L);
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 20L);
        curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");             // 自动支持 gzip/deflate API 响应
    } else {
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);             // 快速探测失效的 CDN 边缘节点以便立即重试
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 512L);           // 512 B/s 下限
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 18L);             // 18 秒无进展快速切节点/续传
    }
    if (freshConnect) {
        curl_easy_setopt(curl, CURLOPT_FRESH_CONNECT, 1L);               // 强制新连接，不复用可能已断开的 keep-alive 套接字
        curl_easy_setopt(curl, CURLOPT_FORBID_REUSE, 1L);                // 传输完成后立即释放 BSD socket
    }
    curl_easy_setopt(curl, CURLOPT_MAXCONNECTS, 2L);                     // 每 handle 最多保留 2 连接，避免耗尽 BSD 会话
    curl_easy_setopt(curl, CURLOPT_MAXAGE_CONN, 20L);                    // 20 秒回收空闲连接，低于多数 CDN keep-alive 超时
    curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(curl, CURLOPT_BUFFERSIZE, 128 * 1024L);             // 接收缓冲区 128KB
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);                      // 启用进度回调（用于取消检测）
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, cancelCallback);    // 取消检测回调
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, token);                 // 传入 stop_token 指针
}

/** @brief 将请求头转换为 libcurl 使用的 curl_slist */
static curl_slist* createHeaders(const std::vector<Header>& requestHeaders) {
    curl_slist* headers = nullptr;

    for (const auto& header : requestHeaders) {
        if (header.name.empty()) continue;
        std::string line = header.name + ": " + header.value;
        auto* next = curl_slist_append(headers, line.c_str());
        if (next) headers = next;
    }
    return headers;
}

/** @brief 执行一次 HTTP 请求，由调用方决定响应体写入内存还是流式回调 */
static void performRequest(const Request& request, Response& response, void* writeData, size_t (*writeCallback)(void*, size_t, size_t, void*), bool isMemoryRequest, long& liveStatusCode) {
    bool usePool = isMemoryRequest && !request.freshConnect;
    ActiveRequestGuard guard(usePool);
    CURL* curl = guard.handle;
    if (!curl) {
        response.networkCode = CURLE_FAILED_INIT;
        response.error = "curl handle unavailable";
        return;
    }

    curl_easy_reset(curl);
    liveStatusCode = 0;

    curl_slist* headers = createHeaders(request.headers);
    std::stop_token token = request.token;
    ProgressData progressData{&request.progress, &token};
    HeaderState headerState{&response.headers, &liveStatusCode};

    setCommonOptions(curl, &token, isMemoryRequest, !usePool);
    if (!request.followRedirects) {
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    }
    if (headers) curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_URL, request.url.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeCallback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, writeData);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, headerCallback);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &headerState);

    if (request.resumeFromOffset > 0) {
        curl_easy_setopt(curl, CURLOPT_RESUME_FROM_LARGE, static_cast<curl_off_t>(request.resumeFromOffset));
    }

    if (request.progress) {
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, progressCallback);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &progressData);
    }

    if (request.method == Method::Post) {
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(request.body.size()));
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, request.body.empty() ? "" : reinterpret_cast<const char*>(request.body.data()));
    } else if (request.method == Method::Head) {
        curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);
    }

    CURLcode res = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response.statusCode);
    if (response.statusCode == 0 && liveStatusCode > 0) {
        response.statusCode = liveStatusCode;
    }
    char* effUrl = nullptr;
    if (curl_easy_getinfo(curl, CURLINFO_EFFECTIVE_URL, &effUrl) == CURLE_OK && effUrl) {
        response.effectiveUrl = effUrl;
    }

    response.networkCode = static_cast<int>(res);
    response.cancelled = (res == CURLE_ABORTED_BY_CALLBACK && token.stop_requested());
    if (res != CURLE_OK) {
        response.error = curl_easy_strerror(res);
    }

    if (headers) curl_slist_free_all(headers);
}

static bool isRetryableTransientError(const Response& r) {
    if (r.cancelled) return false;
    if (r.networkCode == CURLE_COULDNT_RESOLVE_HOST ||
        r.networkCode == CURLE_COULDNT_CONNECT ||
        r.networkCode == CURLE_OPERATION_TIMEDOUT ||
        r.networkCode == CURLE_SSL_CONNECT_ERROR ||
        r.networkCode == CURLE_GOT_NOTHING ||
        r.networkCode == CURLE_SEND_ERROR ||
        r.networkCode == CURLE_RECV_ERROR ||
        r.networkCode == CURLE_PARTIAL_FILE) {
        return true;
    }
    if (r.networkCode == 0 && (r.statusCode == 408 || r.statusCode == 429 || r.statusCode == 500 || r.statusCode == 502 || r.statusCode == 503 || r.statusCode == 504)) {
        return true;
    }
    return false;
}

static void sleepInterruptibleMs(int ms, std::stop_token token) {
    for (int elapsed = 0; elapsed < ms; elapsed += 50) {
        if (g_abortAll.load(std::memory_order_relaxed) || token.stop_requested()) return;
        svcSleepThread(50ULL * 1000 * 1000);
    }
}

// ── 公开接口 ──────────────────────────────────────────

Response requestToMemory(const Request& request) {
    Response response;
    for (int attempt = 0; attempt < 2; ++attempt) {
        response = Response{};
        Request attemptReq = request;
        if (attempt > 0) attemptReq.freshConnect = true;
        long liveStatus = 0;
        MemoryWriteState memState{&response.body, &liveStatus};
        performRequest(attemptReq, response, &memState, writeMemoryCallback, true, liveStatus);
        if ((response.networkCode == 0 && response.statusCode >= 200 && response.statusCode < 300) ||
            !isRetryableTransientError(response) ||
            request.token.stop_requested() ||
            g_abortAll.load(std::memory_order_relaxed)) {
            break;
        }
        sleepInterruptibleMs(350, request.token);
    }
    return response;
}

Response requestStream(const Request& request, const std::function<bool(const uint8_t* data, size_t size)>& onData) {
    Response response;
    long liveStatus = 0;
    StreamData data{&onData, nullptr, &liveStatus};
    performRequest(request, response, &data, writeStreamCallback, false, liveStatus);
    return response;
}

Response requestStreamWithStatus(const Request& request, const std::function<bool(long statusCode, const uint8_t* data, size_t size)>& onData) {
    Response response;
    long liveStatus = 0;
    StreamData data{nullptr, &onData, &liveStatus};
    performRequest(request, response, &data, writeStreamCallback, false, liveStatus);
    return response;
}

} // namespace http
