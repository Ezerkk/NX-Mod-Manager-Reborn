/**
 * api/utils - API 层通用小工具实现
 */

#include "api/utils.hpp"
#include "core/device.hpp"
#include "utils/appLog.hpp"
#include "utils/fsHelper.hpp"
#include "utils/http.hpp"
#include "utils/jsonResp.hpp"

#include <borealis/core/i18n.hpp>
#include <cstdio>
#include <mbedtls/md.h>
#include <switch.h>
#include <vector>

namespace api::utils {

bool isOk(const http::Response& resp) {
    if (resp.networkCode != 0) return false;
    if (resp.statusCode < 200) return false;
    if (resp.statusCode >= 300) return false;
    return true;
}

std::string headerValue(const http::Response& resp, const std::string& name) {
    for (const auto& header : resp.headers) {
        if (header.name == name) return header.value;
    }
    return "";
}

std::string responseErrorMessage(const http::Response& resp) {
    JsonResp json(resp);
    std::string message = json.getString("message");
    if (!message.empty()) return message;
    return brls::getStr("other/api/networkError");
}

std::string getParseErrorMessage() {
    return brls::getStr("other/api/parseError");
}

std::vector<uint8_t> toBytes(const std::string& value) {
    return {value.begin(), value.end()};
}

std::vector<http::Header> baseRequestHeaders() {
    return {
        {"X-Client-Version", std::string("v") + APP_VERSION},
    };
}

http::Request makeRequest(http::Method method, const std::string& url, std::stop_token token) {
    http::Request request;
    request.method = method;
    request.url = url;
    request.token = token;
    request.headers = baseRequestHeaders();
    return request;
}

void setTextBody(http::Request& request, const std::string& body, const std::string& contentType) {
    request.body = toBytes(body);
    addHeader(request.headers, "Content-Type", contentType);
}

http::Response downloadBytes(const std::string& url, const std::vector<http::Header>& headers, std::stop_token token) {
    auto request = makeRequest(http::Method::Get, url, token);
    for (const auto& header : headers) addHeader(request.headers, header.name, header.value);
    return http::requestToMemory(request);
}

http::Response downloadToFile(const std::string& url, const std::string& path, std::function<bool(size_t total, size_t now)> progress, std::stop_token token) {
    http::Response response;

    auto slashPos = path.rfind('/');
    if (slashPos != std::string::npos && slashPos != 0) fs::ensureDir(path.substr(0, slashPos));

    // Start fresh for each download call; partial data is only kept between automatic retries of THIS download
    std::remove(path.c_str());
    int64_t existingBytes = 0;

    constexpr int MAX_ATTEMPTS = 4;
    for (int attempt = 0; attempt < MAX_ATTEMPTS; ++attempt) {
        if (token.stop_requested()) {
            response.cancelled = true;
            break;
        }

        FILE* fp = nullptr;
        bool fileOpened = false;
        bool resumedThisAttempt = false;
        bool writeFailed = false;
        int64_t writtenThisAttempt = 0;
        int64_t attemptResumeOffset = existingBytes;

        // Use clean headers + fresh socket for third-party CDN redirects (avoid stale keep-alive & custom X-* headers)
        http::Request request;
        request.method = http::Method::Get;
        request.url = url;
        request.token = token;
        request.freshConnect = true;
        request.resumeFromOffset = attemptResumeOffset;
        addHeader(request.headers, "Accept", "*/*");
        if (progress) {
            request.progress = [&progress, &resumedThisAttempt, attemptResumeOffset](size_t total, size_t now) -> bool {
                if (attemptResumeOffset > 0 && resumedThisAttempt) {
                    size_t base = static_cast<size_t>(attemptResumeOffset);
                    return progress(total > 0 ? total + base : 0, now + base);
                }
                return progress(total, now);
            };
        }

        response = http::requestStreamWithStatus(request, [&](long statusCode, const uint8_t* data, size_t size) -> bool {
            // Never write HTTP error pages (4xx/5xx) into the target file
            if (statusCode >= 400) return false;

            if (!fileOpened) {
                if (attemptResumeOffset > 0 && statusCode == 206) {
                    fp = std::fopen(path.c_str(), "ab");
                    resumedThisAttempt = true;
                } else {
                    existingBytes = 0;
                    attemptResumeOffset = 0;
                    resumedThisAttempt = false;
                    fp = std::fopen(path.c_str(), "wb");
                }
                if (!fp) {
                    writeFailed = true;
                    return false;
                }
                std::setvbuf(fp, nullptr, _IOFBF, 128 * 1024);
                fileOpened = true;
            }

            if (size == 0) return true;
            if (std::fwrite(data, 1, size, fp) != size) {
                writeFailed = true;
                return false;
            }
            writtenThisAttempt += static_cast<int64_t>(size);
            return true;
        });

        if (fp) {
            // The last buffered bytes only reach the card here: a full SD would otherwise look like a good download
            if (std::fflush(fp) != 0) writeFailed = true;
            if (std::fclose(fp) != 0) writeFailed = true;
            fp = nullptr;
        }

        if (writeFailed && !response.cancelled && !token.stop_requested()) {
            // Downloading again cannot fix a full or read-only card
            appLog::error("Download", "Could not write to the SD card (disk full?): " + path);
            std::remove(path.c_str());
            response.writeFailed = true;
            if (response.networkCode == 0) response.networkCode = 23; // CURLE_WRITE_ERROR, so isOk() is false
            response.error = brls::getStr("other/api/saveFailed");
            return response;
        }

        if (isOk(response)) {
            if (!fileOpened && response.statusCode == 200) {
                // Handle empty 200 response cleanly
                FILE* emptyFp = std::fopen(path.c_str(), "wb");
                if (emptyFp) std::fclose(emptyFp);
            }
            return response;
        }

        if (response.cancelled || token.stop_requested()) {
            std::remove(path.c_str());
            break;
        }

        // Track partial file size for HTTP Range resume on the next retry
        if (response.statusCode == 416 || response.networkCode == 33 /* CURLE_RANGE_ERROR */) {
            std::remove(path.c_str());
            existingBytes = 0;
        } else if (writtenThisAttempt > 0) {
            int64_t onDisk = fs::getFileSize(path);
            existingBytes = (onDisk > 0) ? onDisk : 0;
        } else if (existingBytes == 0) {
            std::remove(path.c_str());
        }

        bool permanentHttpError = (response.statusCode >= 400 && response.statusCode < 500 &&
                                   response.statusCode != 408 && response.statusCode != 416 &&
                                   response.statusCode != 429);
        bool retryable = !permanentHttpError &&
                         ((response.networkCode != 0) ||
                          response.statusCode == 408 || response.statusCode == 416 ||
                          response.statusCode == 429 || response.statusCode >= 500);

        appLog::warn("Download", "Attempt " + std::to_string(attempt + 1) + "/" + std::to_string(MAX_ATTEMPTS) +
            " failed (HTTP=" + std::to_string(response.statusCode) +
            " net=" + std::to_string(response.networkCode) +
            " saved=" + std::to_string(existingBytes) + "B): " + response.error);

        if (!retryable || attempt + 1 >= MAX_ATTEMPTS) {
            std::remove(path.c_str());
            break;
        }

        int backoffMs = 300 * (attempt + 1);
        for (int elapsed = 0; elapsed < backoffMs; elapsed += 50) {
            if (token.stop_requested()) break;
            svcSleepThread(50ULL * 1000 * 1000);
        }
    }

    return response;
}

std::string md5OfFile(const std::string& path, std::stop_token token) {
    fs::FileReader reader;
    if (reader.open(path) != 0) return "";

    // Generic API: mbedtls_md5_*() return void in mbedTLS 2 (CI toolchain) and int in mbedTLS 3
    mbedtls_md_context_t ctx;
    mbedtls_md_init(&ctx);
    bool ok = mbedtls_md_setup(&ctx, mbedtls_md_info_from_type(MBEDTLS_MD_MD5), 0) == 0 && mbedtls_md_starts(&ctx) == 0;
    std::vector<uint8_t> buf(512 * 1024);
    int64_t total = 0;
    while (ok && total < reader.size()) {
        if (token.stop_requested()) {
            ok = false;
            break;
        }
        size_t n = reader.read(buf.data(), buf.size());
        if (n == 0) {
            ok = false; // read error before the end of the file
            break;
        }
        ok = mbedtls_md_update(&ctx, buf.data(), n) == 0;
        total += static_cast<int64_t>(n);
    }
    unsigned char digest[16] = {};
    ok = ok && mbedtls_md_finish(&ctx, digest) == 0;
    mbedtls_md_free(&ctx);
    if (!ok) return "";

    static const char* kHex = "0123456789abcdef";
    std::string hex;
    for (unsigned char c : digest) {
        hex.push_back(kHex[c >> 4]);
        hex.push_back(kHex[c & 0x0F]);
    }
    return hex;
}

void addHeader(std::vector<http::Header>& headers, const std::string& name, const std::string& value) {
    if (name.empty()) return;
    headers.push_back({name, value});
}

} // namespace api::utils
