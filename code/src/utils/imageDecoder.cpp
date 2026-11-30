/**
 * imageDecoder - 通用图片解码工具实现
 *
 * Includes pre-decode dimension guards and aspect-preserving downscaling so decoded
 * RGBA buffers always stay strictly below deko3d's 1 MB scratch pool (DATA_POOL_SIZE),
 * preventing permanent CMemPool dk::MemBlock growth and OOM crashes during long sessions.
 */

#include "utils/imageDecoder.hpp"
#include <algorithm>
#include <borealis/extern/nanovg/stb_image.h>
#include <cmath>
#include <webp/decode.h>

namespace {

constexpr int MAX_SOURCE_DIM = 8192;
constexpr int64_t MAX_SOURCE_PIXELS = 16LL * 1024 * 1024; // 16 MP cap (~64 MB peak decode)
constexpr int64_t MAX_OUTPUT_RGBA_BYTES = 900 * 1024;     // Strictly < deko3d DATA_POOL_SIZE (1 MB)

void computeScaledDimensions(int srcW, int srcH, int maxW, int maxH, int& dstW, int& dstH) {
    dstW = srcW;
    dstH = srcH;
    if (srcW <= 0 || srcH <= 0) return;

    double scale = 1.0;
    if (maxW > 0 && srcW > maxW) scale = std::min(scale, static_cast<double>(maxW) / srcW);
    if (maxH > 0 && srcH > maxH) scale = std::min(scale, static_cast<double>(maxH) / srcH);

    // Also enforce total RGBA byte budget (< deko3d 1 MB scratch pool)
    double curBytes = static_cast<double>(srcW) * static_cast<double>(srcH) * 4.0 * scale * scale;
    if (curBytes > static_cast<double>(MAX_OUTPUT_RGBA_BYTES)) {
        scale *= std::sqrt(static_cast<double>(MAX_OUTPUT_RGBA_BYTES) / curBytes);
    }

    if (scale < 1.0) {
        dstW = std::max(1, static_cast<int>(std::floor(srcW * scale)));
        dstH = std::max(1, static_cast<int>(std::floor(srcH * scale)));
    }
}

imageDecoder::DecodedImage downscaleRgba(const uint8_t* src, int srcW, int srcH, int dstW, int dstH) {
    imageDecoder::DecodedImage out;
    if (!src || srcW <= 0 || srcH <= 0 || dstW <= 0 || dstH <= 0) return out;

    out.width = dstW;
    out.height = dstH;
    out.pixels.resize(static_cast<size_t>(dstW) * static_cast<size_t>(dstH) * 4);

    if (dstW == srcW && dstH == srcH) {
        std::copy(src, src + out.pixels.size(), out.pixels.begin());
        return out;
    }

    // Fast bilinear downscale
    const float scaleX = static_cast<float>(srcW) / static_cast<float>(dstW);
    const float scaleY = static_cast<float>(srcH) / static_cast<float>(dstH);

    for (int y = 0; y < dstH; ++y) {
        float sy = (static_cast<float>(y) + 0.5f) * scaleY - 0.5f;
        int y0 = std::clamp(static_cast<int>(std::floor(sy)), 0, srcH - 1);
        int y1 = std::min(y0 + 1, srcH - 1);
        float fy = std::clamp(sy - static_cast<float>(y0), 0.0f, 1.0f);

        const uint8_t* row0 = src + static_cast<size_t>(y0) * static_cast<size_t>(srcW) * 4;
        const uint8_t* row1 = src + static_cast<size_t>(y1) * static_cast<size_t>(srcW) * 4;
        uint8_t* dstRow = out.pixels.data() + static_cast<size_t>(y) * static_cast<size_t>(dstW) * 4;

        for (int x = 0; x < dstW; ++x) {
            float sx = (static_cast<float>(x) + 0.5f) * scaleX - 0.5f;
            int x0 = std::clamp(static_cast<int>(std::floor(sx)), 0, srcW - 1);
            int x1 = std::min(x0 + 1, srcW - 1);
            float fx = std::clamp(sx - static_cast<float>(x0), 0.0f, 1.0f);

            const uint8_t* p00 = row0 + static_cast<size_t>(x0) * 4;
            const uint8_t* p10 = row0 + static_cast<size_t>(x1) * 4;
            const uint8_t* p01 = row1 + static_cast<size_t>(x0) * 4;
            const uint8_t* p11 = row1 + static_cast<size_t>(x1) * 4;

            float w00 = (1.0f - fx) * (1.0f - fy);
            float w10 = fx * (1.0f - fy);
            float w01 = (1.0f - fx) * fy;
            float w11 = fx * fy;

            uint8_t* d = dstRow + static_cast<size_t>(x) * 4;
            for (int c = 0; c < 4; ++c) {
                float val = p00[c] * w00 + p10[c] * w10 + p01[c] * w01 + p11[c] * w11 + 0.5f;
                d[c] = static_cast<uint8_t>(std::clamp(static_cast<int>(val), 0, 255));
            }
        }
    }
    return out;
}

imageDecoder::DecodedImage decodeStb(const uint8_t* data, size_t size, int maxW, int maxH) {
    if (!data || size == 0 || size > static_cast<size_t>(INT32_MAX)) return {};

    int infoW = 0, infoH = 0, infoComp = 0;
    if (!stbi_info_from_memory(data, static_cast<int>(size), &infoW, &infoH, &infoComp)) return {};
    if (infoW <= 0 || infoH <= 0 || infoW > MAX_SOURCE_DIM || infoH > MAX_SOURCE_DIM) return {};
    if (static_cast<int64_t>(infoW) * static_cast<int64_t>(infoH) > MAX_SOURCE_PIXELS) return {};

    int width = 0, height = 0, channels = 0;
    uint8_t* rgba = stbi_load_from_memory(data, static_cast<int>(size), &width, &height, &channels, 4);
    if (!rgba) return {};

    int dstW = width, dstH = height;
    computeScaledDimensions(width, height, maxW, maxH, dstW, dstH);
    auto image = downscaleRgba(rgba, width, height, dstW, dstH);
    stbi_image_free(rgba);
    return image;
}

} // namespace

namespace imageDecoder {

DecodedImage decodeJpeg(const uint8_t* data, size_t size, int maxW, int maxH) {
    return decodeStb(data, size, maxW, maxH);
}

DecodedImage decodePng(const uint8_t* data, size_t size, int maxW, int maxH) {
    return decodeStb(data, size, maxW, maxH);
}

DecodedImage decodeWebp(const uint8_t* data, size_t size, int maxW, int maxH) {
    if (!data || size == 0) return {};

    int srcW = 0, srcH = 0;
    if (!WebPGetInfo(data, size, &srcW, &srcH)) return {};
    if (srcW <= 0 || srcH <= 0 || srcW > MAX_SOURCE_DIM || srcH > MAX_SOURCE_DIM) return {};
    if (static_cast<int64_t>(srcW) * static_cast<int64_t>(srcH) > MAX_SOURCE_PIXELS) return {};

    int dstW = srcW, dstH = srcH;
    computeScaledDimensions(srcW, srcH, maxW, maxH, dstW, dstH);

    WebPDecoderConfig config;
    if (!WebPInitDecoderConfig(&config)) return {};

    DecodedImage image;
    image.width = dstW;
    image.height = dstH;
    image.pixels.resize(static_cast<size_t>(dstW) * static_cast<size_t>(dstH) * 4);

    config.output.colorspace = MODE_RGBA;
    config.output.u.RGBA.rgba = image.pixels.data();
    config.output.u.RGBA.stride = dstW * 4;
    config.output.u.RGBA.size = image.pixels.size();
    config.output.is_external_memory = 1;

    if (dstW != srcW || dstH != srcH) {
        config.options.use_scaling = 1;
        config.options.scaled_width = dstW;
        config.options.scaled_height = dstH;
    }

    VP8StatusCode status = WebPDecode(data, size, &config);
    WebPFreeDecBuffer(&config.output);
    if (status != VP8_STATUS_OK) return {};
    return image;
}

DecodedImage decodeAuto(const uint8_t* data, size_t size, int maxW, int maxH) {
    if (!data || size < 4) return {};
    if (size >= 12 &&
        data[0] == 'R' && data[1] == 'I' && data[2] == 'F' && data[3] == 'F' &&
        data[8] == 'W' && data[9] == 'E' && data[10] == 'B' && data[11] == 'P') {
        return decodeWebp(data, size, maxW, maxH);
    }
    return decodeStb(data, size, maxW, maxH);
}

} // namespace imageDecoder
