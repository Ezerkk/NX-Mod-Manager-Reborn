/**
 * imageDecoder - 通用图片解码工具
 *
 * 将 JPEG、PNG 和 WebP 二进制数据解码为 RGBA 像素数据。
 * 只负责 CPU 解码，不创建 NanoVG 纹理，也不操作纹理缓存。
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace imageDecoder {

struct DecodedImage {
    std::vector<uint8_t> pixels;
    int width = 0;
    int height = 0;
};

/** @brief 将 JPEG 二进制数据解码为 RGBA 像素（超过 maxW/maxH 时自动等比缩放，避免爆显存/scratchPool） */
DecodedImage decodeJpeg(const uint8_t* data, size_t size, int maxW = 512, int maxH = 360);

/** @brief 将 PNG 二进制数据解码为 RGBA 像素 */
DecodedImage decodePng(const uint8_t* data, size_t size, int maxW = 512, int maxH = 360);

/** @brief 将 WebP 二进制数据解码为 RGBA 像素 */
DecodedImage decodeWebp(const uint8_t* data, size_t size, int maxW = 512, int maxH = 360);

/** @brief 自动检测图片格式（WebP/JPEG/PNG）并解码为 RGBA 像素 */
DecodedImage decodeAuto(const uint8_t* data, size_t size, int maxW = 512, int maxH = 360);

} // namespace imageDecoder
