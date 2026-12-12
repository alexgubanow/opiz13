// SPDX-License-Identifier: MIT
//
// Drawing on the OLED through kernel modesetting (KMS), with plain DRM ioctls.
//
//   Canvas  - 128x64 one-bit pixels, text and simple graphics
//   Font    - a PSF2 console font (image/fonts/opiz13-6x8.psf)
//   Display - finds the opiz13-oled DRM device, becomes its master, and
//             shows a Canvas through a dumb buffer. While we hold it, the
//             console stays off the panel; when we close it, the kernel's
//             fbdev emulation puts the console back.

#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace opiz13 {

constexpr int OLED_W = 128;
constexpr int OLED_H = 64;

class Font {
public:
    explicit Font(const std::string& path);   // PSF2 only
    int width() const { return w_; }
    int height() const { return h_; }
    // Row bits of glyph @c, most significant bit = leftmost pixel.
    const uint8_t* glyph(unsigned char c) const;
    int row_bytes() const { return (w_ + 7) / 8; }

private:
    int w_ = 0, h_ = 0;
    unsigned count_ = 0;
    std::vector<uint8_t> data_;
};

class Canvas {
public:
    void clear() { px_.assign(OLED_W * OLED_H, 0); }
    void pixel(int x, int y, bool on = true);
    bool get(int x, int y) const;
    void hline(int x0, int x1, int y);
    void vline(int x, int y0, int y1);
    void fill(int x, int y, int w, int h, bool on = true);
    void invert(int x, int y, int w, int h);
    // Draws @s with its top-left at (x, y); returns the x after the last char.
    int text(const Font& f, int x, int y, std::string_view s);
    // Text right-aligned so it ends at @right.
    void text_right(const Font& f, int right, int y, std::string_view s);

    const std::vector<uint8_t>& pixels() const { return px_; }

private:
    std::vector<uint8_t> px_ = std::vector<uint8_t>(OLED_W * OLED_H, 0);
};

class Display {
public:
    Display();
    Display(const Display&) = delete;
    Display& operator=(const Display&) = delete;
    ~Display();

    void show(const Canvas& c);

private:
    int fd_ = -1;
    uint32_t crtc_ = 0, conn_ = 0, fb_ = 0, handle_ = 0, pitch_ = 0;
    uint64_t size_ = 0;
    uint8_t* map_ = nullptr;
    std::vector<uint8_t> shown_;   // last frame sent, to skip unchanged ones
    bool dirty_all();   // flush the whole frame to the panel
};

}   // namespace opiz13
