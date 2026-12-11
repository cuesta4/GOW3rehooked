// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <vector>

namespace Gow3::ImageResize {

struct Image {
    int w = 0, h = 0, c = 1;
    std::vector<float> px;
    Image() = default;
    Image(int w, int h, int c, float fill = 0) : w(w), h(h), c(c), px(size_t(w) * h * c, fill) {}
    float& at(int x, int y, int k = 0) { return px[(size_t(y) * w + x) * c + k]; }
    float at(int x, int y, int k = 0) const { return px[(size_t(y) * w + x) * c + k]; }
};

inline double Lanczos(double x) {
    const auto sinc = [](double v) { return v ? std::sin(v * std::numbers::pi) / (v * std::numbers::pi) : 1.; };
    return -3 < x && x < 3 ? sinc(x) * sinc(x / 3) : 0;
}

// Pillow's resampling (the filter widened when shrinking), one axis at a time.
inline Image Resize(const Image& src, int w, int h, double (*filter)(double), double support) {
    if (w == src.w && h == src.h) return src;
    struct Taps { int first; std::vector<double> w; };
    const auto taps = [&](int in, int out) {
        const double scale = double(in) / out, filterscale = std::max(scale, 1.), reach = support * filterscale;
        std::vector<Taps> t(out);
        for (int i = 0; i < out; ++i) {
            const double center = (i + 0.5) * scale;
            const int lo = std::max(int(center - reach + 0.5), 0), hi = std::min(int(center + reach + 0.5), in);
            double total = 0;
            t[i].first = lo;
            for (int x = lo; x < hi; ++x) total += t[i].w.emplace_back(filter((x - center + 0.5) / filterscale));
            if (total)
                for (double& v : t[i].w) v /= total;
        }
        return t;
    };
    const auto across = taps(src.w, w), down = taps(src.h, h);
    Image mid(w, src.h, src.c), out(w, h, src.c);
    for (int y = 0; y < src.h; ++y)
        for (int x = 0; x < w; ++x)
            for (int k = 0; k < src.c; ++k) {
                double v = 0;
                for (size_t i = 0; i < across[x].w.size(); ++i) v += across[x].w[i] * src.at(across[x].first + int(i), y, k);
                mid.at(x, y, k) = float(v);
            }
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            for (int k = 0; k < src.c; ++k) {
                double v = 0;
                for (size_t i = 0; i < down[y].w.size(); ++i) v += down[y].w[i] * mid.at(x, down[y].first + int(i), k);
                out.at(x, y, k) = float(v);
            }
    return out;
}

// Filter RGBA with premultiplied alpha, then restore straight alpha for the texture.
inline std::vector<std::uint8_t> ResizeRgba(const std::uint8_t* pixels, int width, int height, int w, int h, int stride = 0) {
    Image source(width, height, 4);
    if (!stride) stride = width * 4;
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x) {
            const auto* p = pixels + size_t(y) * stride + x * 4;
            const float alpha = p[3] / 255.0f;
            for (int channel = 0; channel < 3; ++channel) source.at(x, y, channel) = p[channel] * alpha;
            source.at(x, y, 3) = p[3];
        }
    const auto resized = Resize(source, w, h, Lanczos, 3);
    std::vector<std::uint8_t> rgba(resized.px.size());
    const auto byte = [](float value) { return std::uint8_t(std::nearbyint(std::clamp(value, 0.0f, 255.0f))); };
    for (size_t i = 0; i < rgba.size(); i += 4) {
        const float alpha = resized.px[i + 3];
        rgba[i + 3] = byte(alpha);
        if (rgba[i + 3] == 0) continue;
        for (int channel = 0; channel < 3; ++channel)
            rgba[i + channel] = byte(resized.px[i + channel] * (255.0f / alpha));
    }
    return rgba;
}

}
