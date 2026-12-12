// SPDX-License-Identifier: MIT

#include "display.hpp"

#include <drm/drm.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_mode.h>

#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <system_error>

namespace fs = std::filesystem;

namespace opiz13 {

namespace {

[[noreturn]] void fail(const std::string& what) {
    throw std::system_error(errno, std::generic_category(), what);
}

int drm_ioctl(int fd, unsigned long req, void* arg) {
    int r;
    do r = ::ioctl(fd, req, arg);
    while (r < 0 && (errno == EINTR || errno == EAGAIN));
    return r;
}

template <typename T>
uint64_t ptr(T* p) {
    return reinterpret_cast<uintptr_t>(p);
}

// The DRM device whose driver is opiz13-oled (there may be an HDMI card too).
int open_oled_card() {
    for (const auto& e : fs::directory_iterator("/dev/dri")) {
        const auto name = e.path().filename().string();
        if (name.rfind("card", 0) != 0) continue;
        const int fd = ::open(e.path().c_str(), O_RDWR | O_CLOEXEC);
        if (fd < 0) continue;
        char drv[64] = {};
        drm_version v{};
        v.name = drv;
        v.name_len = sizeof drv - 1;
        if (drm_ioctl(fd, DRM_IOCTL_VERSION, &v) == 0 && std::string(drv) == "opiz13-oled")
            return fd;
        ::close(fd);
    }
    throw std::runtime_error("no opiz13-oled DRM device: is the driver loaded?");
}

}   // namespace

// --- Font ------------------------------------------------------------------------------

Font::Font(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) throw std::runtime_error("can't open font " + path);
    uint32_t h[8];
    if (!f.read(reinterpret_cast<char*>(h), sizeof h) || h[0] != 0x864ab572u)
        throw std::runtime_error(path + ": not a PSF2 font");
    const uint32_t header_size = h[2], glyphs = h[4], bytes = h[5];
    h_ = static_cast<int>(h[6]);
    w_ = static_cast<int>(h[7]);
    if (bytes != static_cast<uint32_t>(h_ * row_bytes()) || glyphs < 128)
        throw std::runtime_error(path + ": unexpected PSF2 layout");
    count_ = glyphs;
    data_.resize(static_cast<size_t>(glyphs) * bytes);
    f.seekg(header_size);
    if (!f.read(reinterpret_cast<char*>(data_.data()), static_cast<std::streamsize>(data_.size())))
        throw std::runtime_error(path + ": truncated");
}

const uint8_t* Font::glyph(unsigned char c) const {
    if (c >= count_) c = '?';
    return &data_[static_cast<size_t>(c) * h_ * row_bytes()];
}

// --- Canvas ----------------------------------------------------------------------------

void Canvas::pixel(int x, int y, bool on) {
    if (x < 0 || y < 0 || x >= OLED_W || y >= OLED_H) return;
    px_[y * OLED_W + x] = on;
}

bool Canvas::get(int x, int y) const {
    if (x < 0 || y < 0 || x >= OLED_W || y >= OLED_H) return false;
    return px_[y * OLED_W + x];
}

void Canvas::hline(int x0, int x1, int y) {
    for (int x = x0; x <= x1; ++x) pixel(x, y);
}

void Canvas::vline(int x, int y0, int y1) {
    if (y0 > y1) std::swap(y0, y1);
    for (int y = y0; y <= y1; ++y) pixel(x, y);
}

void Canvas::fill(int x, int y, int w, int h, bool on) {
    for (int j = y; j < y + h; ++j)
        for (int i = x; i < x + w; ++i) pixel(i, j, on);
}

void Canvas::invert(int x, int y, int w, int h) {
    for (int j = y; j < y + h; ++j)
        for (int i = x; i < x + w; ++i) pixel(i, j, !get(i, j));
}

int Canvas::text(const Font& f, int x, int y, std::string_view s) {
    for (unsigned char c : s) {
        const uint8_t* g = f.glyph(c);
        for (int row = 0; row < f.height(); ++row)
            for (int col = 0; col < f.width(); ++col)
                if (g[row * f.row_bytes() + col / 8] & (0x80 >> (col % 8))) pixel(x + col, y + row);
        x += f.width();
    }
    return x;
}

void Canvas::text_right(const Font& f, int right, int y, std::string_view s) {
    text(f, right - static_cast<int>(s.size()) * f.width(), y, s);
}

// --- Display ---------------------------------------------------------------------------

Display::Display() {
    fd_ = open_oled_card();
    // The first process to open a card is its master already; this makes it
    // explicit and fails clearly if someone else holds the display.
    if (drm_ioctl(fd_, DRM_IOCTL_SET_MASTER, nullptr) < 0) fail("become DRM master (display in use: another opiz13d, service or tty1 console?)");

    // One CRTC, one connector, one mode: ask the driver for them.
    drm_mode_card_res res{};
    if (drm_ioctl(fd_, DRM_IOCTL_MODE_GETRESOURCES, &res) < 0) fail("get DRM resources");
    std::vector<uint32_t> crtcs(res.count_crtcs), conns(res.count_connectors);
    drm_mode_card_res res2{};
    res2.count_crtcs = res.count_crtcs;
    res2.crtc_id_ptr = ptr(crtcs.data());
    res2.count_connectors = res.count_connectors;
    res2.connector_id_ptr = ptr(conns.data());
    if (drm_ioctl(fd_, DRM_IOCTL_MODE_GETRESOURCES, &res2) < 0) fail("get DRM resources");
    if (crtcs.empty() || conns.empty()) throw std::runtime_error("OLED has no CRTC or connector");
    crtc_ = crtcs[0];
    conn_ = conns[0];

    drm_mode_get_connector conn{};
    conn.connector_id = conn_;
    if (drm_ioctl(fd_, DRM_IOCTL_MODE_GETCONNECTOR, &conn) < 0) fail("get connector");
    std::vector<drm_mode_modeinfo> modes(conn.count_modes);
    drm_mode_get_connector conn2{};
    conn2.connector_id = conn_;
    conn2.count_modes = conn.count_modes;
    conn2.modes_ptr = ptr(modes.data());
    if (drm_ioctl(fd_, DRM_IOCTL_MODE_GETCONNECTOR, &conn2) < 0) fail("get connector modes");
    if (modes.empty()) throw std::runtime_error("OLED connector reports no mode");
    drm_mode_modeinfo mode = modes[0];

    // A buffer in system memory the driver converts to 1 bit per pixel.
    drm_mode_create_dumb cd{};
    cd.width = OLED_W;
    cd.height = OLED_H;
    cd.bpp = 32;
    if (drm_ioctl(fd_, DRM_IOCTL_MODE_CREATE_DUMB, &cd) < 0) fail("create dumb buffer");
    handle_ = cd.handle;
    pitch_ = cd.pitch;
    size_ = cd.size;

    drm_mode_fb_cmd2 fb{};
    fb.width = OLED_W;
    fb.height = OLED_H;
    fb.pixel_format = DRM_FORMAT_XRGB8888;
    fb.handles[0] = handle_;
    fb.pitches[0] = pitch_;
    if (drm_ioctl(fd_, DRM_IOCTL_MODE_ADDFB2, &fb) < 0) fail("add framebuffer");
    fb_ = fb.fb_id;

    drm_mode_map_dumb md{};
    md.handle = handle_;
    if (drm_ioctl(fd_, DRM_IOCTL_MODE_MAP_DUMB, &md) < 0) fail("map dumb buffer");
    void* m = ::mmap(nullptr, size_, PROT_READ | PROT_WRITE, MAP_SHARED, fd_, static_cast<off_t>(md.offset));
    if (m == MAP_FAILED) fail("mmap dumb buffer");
    map_ = static_cast<uint8_t*>(m);
    std::memset(map_, 0, size_);

    drm_mode_crtc crtc{};
    crtc.crtc_id = crtc_;
    crtc.fb_id = fb_;
    crtc.set_connectors_ptr = ptr(&conn_);
    crtc.count_connectors = 1;
    crtc.mode = mode;
    crtc.mode_valid = 1;
    if (drm_ioctl(fd_, DRM_IOCTL_MODE_SETCRTC, &crtc) < 0) fail("set CRTC");
}

Display::~Display() {
    // Blank the panel before the console gets it back. The console redraws only
    // its character cells (21 x 6 px = 126 of 128 columns), so whatever the
    // dashboard last drew in the two right-hand columns would stay there.
    if (map_ && fb_) {
        std::memset(map_, 0, size_);
        dirty_all();   // best effort: a destructor must not throw
    }
    if (map_) ::munmap(map_, size_);
    if (fb_) {
        uint32_t id = fb_;
        drm_ioctl(fd_, DRM_IOCTL_MODE_RMFB, &id);
    }
    if (handle_) {
        drm_mode_destroy_dumb dd{};
        dd.handle = handle_;
        drm_ioctl(fd_, DRM_IOCTL_MODE_DESTROY_DUMB, &dd);
    }
    if (fd_ >= 0) ::close(fd_);   // fbdev emulation restores the console
}

void Display::show(const Canvas& c) {
    if (c.pixels() == shown_) return;   // nothing changed: no SPI traffic
    for (int y = 0; y < OLED_H; ++y) {
        auto* row = reinterpret_cast<uint32_t*>(map_ + static_cast<size_t>(y) * pitch_);
        for (int x = 0; x < OLED_W; ++x) row[x] = c.pixels()[y * OLED_W + x] ? 0x00FFFFFFu : 0;
    }
    shown_ = c.pixels();

    if (!dirty_all()) fail("flush framebuffer");
}

// The buffer lives in system memory: tell the driver it changed (it sends the
// frame over SPI before the ioctl returns).
bool Display::dirty_all() {
    drm_clip_rect clip{0, 0, OLED_W, OLED_H};
    drm_mode_fb_dirty_cmd dirty{};
    dirty.fb_id = fb_;
    dirty.num_clips = 1;
    dirty.clips_ptr = ptr(&clip);
    return drm_ioctl(fd_, DRM_IOCTL_MODE_DIRTYFB, &dirty) == 0;
}

}   // namespace opiz13
