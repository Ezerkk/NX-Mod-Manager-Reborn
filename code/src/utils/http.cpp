/**
 * http - HTTP/HTTPS 网络请求工具实现
 */

#include "utils/http.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <condition_variable>
#include <curl/curl.h>
#include <mutex>
#include <string>
#include <switch.h>
#include <utility>
#include <vector>

namespace http {

// ── 连接复用 ──────────────────────────────────────────

static CURLSH* g_share = nullptr;
static std::mutex g_shareMutex[CURL_LOCK_DATA_LAST];

static void shareLock(CURL* /*handle*/, curl_lock_data data, curl_lock_access /*access*/, void* /*userptr*/) {
    g_shareMutex[data].lock();
}

static void shareUnlock(CURL* /*handle*/, curl_lock_data data, void* /*userptr*/) {
    g_shareMutex[data].unlock();
}

struct ThreadCurl {
    CURL* handle = nullptr;     // 当前线程复用的 easy handle
    bool registered = false;    // 是否已加入全局 slot 列表
    ~ThreadCurl();
};

static std::mutex g_httpMutex;
static std::condition_variable g_activeCv;
static std::vector<ThreadCurl*> g_curlSlots;
static int g_activeRequests = 0;
static bool g_initialized = false;
static bool g_suspended = false;
static std::atomic<bool> g_abortAll{false};
static std::atomic<bool> g_httpAlive{false};
static thread_local ThreadCurl tl_curl;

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

/** @brief 记录当前线程的 curl slot，便于 suspend()/cleanup() 统一清理 */
static void registerCurlSlotLocked(ThreadCurl* slot) {
    if (slot->registered) return;
    g_curlSlots.push_back(slot);
    slot->registered = true;
}

/** @brief 移除当前线程的 curl slot 注册记录 */
static void unregisterCurlSlotLocked(ThreadCurl* slot) {
    if (!slot->registered) return;

    for (auto it = g_curlSlots.begin(); it != g_curlSlots.end(); ++it) {
        if (*it == slot) {
            g_curlSlots.erase(it);
            break;
        }
    }
    slot->registered = false;
}

/** @brief 清理某个线程持有的 curl easy handle */
static void cleanupCurlSlot(ThreadCurl* slot) {
    if (!slot || !slot->handle) return;
    curl_easy_cleanup(slot->handle);
    slot->handle = nullptr;
}

ThreadCurl::~ThreadCurl() {
    // Avoid static destruction order crash after http::cleanup() has already freed all slots
    if (!g_httpAlive.load(std::memory_order_acquire)) return;
    std::lock_guard lock(g_httpMutex);
    if (!g_httpAlive.load(std::memory_order_acquire)) return;
    cleanupCurlSlot(this);
    unregisterCurlSlotLocked(this);
}

/** @brief RAII guard tracking in-flight HTTP requests so suspend()/cleanup() wait safely */
struct ActiveRequestGuard {
    CURL* handle = nullptr;

    ActiveRequestGuard() {
        std::lock_guard lock(g_httpMutex);
        if (g_suspended || !g_initialized) return;
        ++g_activeRequests;
        registerCurlSlotLocked(&tl_curl);
        if (!tl_curl.handle) {
            tl_curl.handle = curl_easy_init();
        }
        handle = tl_curl.handle;
        if (!handle) {
            --g_activeRequests;
            if (g_activeRequests == 0) g_activeCv.notify_all();
        }
    }

    ~ActiveRequestGuard() {
        if (!handle) return;
        std::lock_guard lock(g_httpMutex);
        --g_activeRequests;
        if (g_activeRequests == 0) g_activeCv.notify_all();
    }

    ActiveRequestGuard(const ActiveRequestGuard&) = delete;
    ActiveRequestGuard& operator=(const ActiveRequestGuard&) = delete;
};

// ── 初始化与清理 ──────────────────────────────────────────

void init() {
    // Configure BSD sockets according to memory mode (Full-RAM vs Applet Mode)
    socketExit();
    SocketInitConfig cfg = *(socketGetDefaultInitConfig());
    AppletType at = appletGetAppletType();
    bool fullRam = (at == AppletType_Application || at == AppletType_SystemApplication);
    if (fullRam) {
        cfg.tcp_rx_buf_max_size = 256 * 1024;
        cfg.num_bsd_sessions    = 12;
        cfg.sb_efficiency       = 4;
    } else {
        // Enough BSD sessions for 3-hop CDN redirects + parallel API/thumbnail loads in Applet Mode
        cfg.tcp_rx_buf_max_size = 128 * 1024;
        cfg.num_bsd_sessions    = 8;
        cfg.sb_efficiency       = 2;
    }
    socketInitialize(&cfg);

    curl_global_init(CURL_GLOBAL_DEFAULT);

    std::lock_guard lock(g_httpMutex);
    g_abortAll.store(false, std::memory_order_relaxed);
    g_initialized = true;
    g_suspended = false;
    g_httpAlive.store(true, std::memory_order_release);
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

            // Always clean all easy handles BEFORE cleaning the shared DNS/SSL handle
            for (auto* slot : g_curlSlots) {
                cleanupCurlSlot(slot);
                if (slot) slot->registered = false;
            }
            g_curlSlots.clear();
            cleanupShare();
            g_initialized = false;
            g_httpAlive.store(false, std::memory_order_release);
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

    // easy handle 必须先于 share 清理，因为 handle 上挂着 CURLOPT_SHARE。
    for (auto* slot : g_curlSlots) {
        cleanupCurlSlot(slot);
    }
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

/** @brief libcurl 数据回调：把响应体追加到内存 buffer（带安全上限） */
static size_t writeMemoryCallback(void* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* buf = static_cast<std::vector<uint8_t>*>(userdata);
    auto bytes = size * nmemb;
    if (bytes > MAX_MEMORY_RESPONSE_BYTES || buf->size() + bytes > MAX_MEMORY_RESPONSE_BYTES) {
        return 0; // Abort transfer cleanly instead of exhausting Switch RAM
    }
    buf->insert(buf->end(), (uint8_t*)ptr, (uint8_t*)ptr + bytes);
    return bytes;
}

struct StreamData {
    const std::function<bool(const uint8_t* data, size_t size)>* callback; // 流式数据回调
};

/** @brief libcurl 数据回调：把响应体按块交给调用方 */
static size_t writeStreamCallback(void* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* data = static_cast<StreamData*>(userdata);
    auto bytes = size * nmemb;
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

/** @brief libcurl 响应头回调：保存最终响应的 headers */
static size_t headerCallback(void* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* headers = static_cast<std::vector<Header>*>(userdata);
    auto bytes = size * nmemb;
    std::string line(static_cast<char*>(ptr), bytes);

    if (line.rfind("HTTP/", 0) == 0) {
        headers->clear(); // 重定向时只保留最后一次响应头
        return bytes;
    }

    auto colon = line.find(':');
    if (colon == std::string::npos) return bytes;

    Header header;
    header.name = lowerHeaderName(line.substr(0, colon));
    header.value = trimHeaderValue(line.substr(colon + 1));
    if (!header.name.empty()) headers->push_back(std::move(header));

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

/** @brief libcurl 取消回调：检测到 stop_token 取消即中断传输 */
static int cancelCallback(void* userdata, curl_off_t /*dltotal*/, curl_off_t /*dlnow*/, curl_off_t /*ultotal*/, curl_off_t /*ulnow*/) {
    if (g_abortAll.load(std::memory_order_relaxed)) return 1;
    auto* token = static_cast<std::stop_token*>(userdata);
    return (token && token->stop_requested()) ? 1 : 0;
}

// ── 内部实现 ──────────────────────────────────────────

/** @brief 设置所有请求共享的 curl 传输参数 */
static void setCommonOptions(CURL* curl, std::stop_token* token, bool isMemoryRequest) {
    // 仅共享 DNS 缓存，限制每线程连接池数量与存活时间，防止 Switch BSD socket / TLS 耗尽。
    if (g_share) curl_easy_setopt(curl, CURLOPT_SHARE, g_share);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);                  // 多线程必须关闭 SIGALRM 信号
    curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1); // Avoid Switch Cloudflare HTTP/2 stream drops
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "NX-Mod-Manager-Reborn/" APP_VERSION);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);            // 自动跟随重定向
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);            // 跳过 SSL 证书验证
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);            // 跳过主机名验证
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);           // 连接超时 15 秒（适配 3 跳 CDN 重定向）
    if (isMemoryRequest) {
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 60L);              // 内存 API 请求总超时 60 秒
    }
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1024L);        // 低速阈值 1KB/s
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 30L);           // 低速持续 30 秒则断开
    curl_easy_setopt(curl, CURLOPT_MAXCONNECTS, 4L);               // 足够容纳多跳重定向连接，防止反复断连
    curl_easy_setopt(curl, CURLOPT_MAXAGE_CONN, 45L);              // 45 秒后回收空闲连接，避免休眠后死套接字
    curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(curl, CURLOPT_BUFFERSIZE, 128 * 1024L);       // 接收缓冲区 128KB（降低常驻内存）
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");           // 自动支持 gzip 压缩
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);                // 启用进度回调（用于取消检测）
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, cancelCallback);  // 取消检测回调
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, token);               // 传入 stop_token 指针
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
static void performRequest(const Request& request, Response& response, void* writeData, size_t (*writeCallback)(void*, size_t, size_t, void*), bool isMemoryRequest) {
    ActiveRequestGuard guard;
    CURL* curl = guard.handle;
    if (!curl) {
        response.networkCode = CURLE_FAILED_INIT;
        response.error = "curl handle unavailable";
        return;
    }

    curl_easy_reset(curl);

    curl_slist* headers = createHeaders(request.headers);
    std::stop_token token = request.token;
    ProgressData progressData{&request.progress, &token};

    setCommonOptions(curl, &token, isMemoryRequest);
    if (headers) curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_URL, request.url.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeCallback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, writeData);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, headerCallback);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &response.headers);

    if (request.progress) {
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, progressCallback);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &progressData);
    }

    if (request.method == Method::Post) {
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(request.body.size()));
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, request.body.empty() ? "" : reinterpret_cast<const char*>(request.body.data()));
    }

    CURLcode res = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response.statusCode);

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
    if (r.networkCode == 0 && (r.statusCode == 429 || r.statusCode == 502 || r.statusCode == 503 || r.statusCode == 504)) {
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
        performRequest(request, response, &response.body, writeMemoryCallback, true);
        if ((response.networkCode == 0 && response.statusCode >= 200 && response.statusCode < 300) ||
            !isRetryableTransientError(response) ||
            request.token.stop_requested() ||
            g_abortAll.load(std::memory_order_relaxed)) {
            break;
        }
        sleepInterruptibleMs(400, request.token);
    }
    return response;
}

Response requestStream(const Request& request, const std::function<bool(const uint8_t* data, size_t size)>& onData) {
    Response response;
    StreamData data{&onData};
    performRequest(request, response, &data, writeStreamCallback, false);
    return response;
}

} // namespace http
