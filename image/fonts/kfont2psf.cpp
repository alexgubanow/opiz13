// SPDX-License-Identifier: MIT
//
// kfont2psf: turns a Linux kernel built-in console font (lib/fonts/font_*.c)
// into a PSF2 file that setfont can load at runtime, so the OLED gets the
// kernel's small fonts without a kernel that has them compiled in.
//
//   kfont2psf font_mini_4x6.c 4 6 opiz13-4x6.psf
//
// Kernel font data: 256 glyphs, one byte per row (fonts up to 8 wide), most
// significant bit = leftmost pixel. PSF2 stores rows the same way, padded to
// whole bytes, so each byte is copied with the unused low bits cleared.

#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <regex>
#include <sstream>
#include <string>
#include <vector>

int main(int argc, char** argv) {
    if (argc != 5) {
        std::cerr << "usage: kfont2psf FONT.c WIDTH HEIGHT OUT.psf\n";
        return 1;
    }
    const unsigned width = std::stoul(argv[2]), height = std::stoul(argv[3]);
    if (width < 1 || width > 8) {
        std::cerr << "only fonts up to 8 pixels wide\n";
        return 1;
    }
    std::ifstream in(argv[1]);
    std::stringstream ss;
    ss << in.rdbuf();
    std::string src = ss.str();

    // Comments hold hex too ("/* 0 0x00 '^@' */"): strip them first.
    src = std::regex_replace(src, std::regex(R"(/\*[\s\S]*?\*/)"), " ");
    // The glyph data follows the header words "{ 0, 0, FONTDATAMAX, 0 }, {".
    const auto start = src.find("FONTDATAMAX, 0 }");
    if (start == std::string::npos) {
        std::cerr << "no font data block found\n";
        return 1;
    }
    std::vector<uint8_t> data;
    const std::regex hex(R"(0x([0-9a-fA-F]{2})\s*,?)");
    for (auto it = std::sregex_iterator(src.begin() + start, src.end(), hex);
         it != std::sregex_iterator(); ++it)
        data.push_back(static_cast<uint8_t>(std::stoul((*it)[1], nullptr, 16)));

    const unsigned glyphs = 256;
    if (data.size() != glyphs * height) {
        std::cerr << "expected " << glyphs * height << " bytes, found " << data.size() << "\n";
        return 1;
    }
    const uint8_t mask = static_cast<uint8_t>(0xFF << (8 - width));

    // PSF2 header: magic, version, header size, flags, glyph count,
    // bytes per glyph, height, width (all little-endian u32).
    const uint32_t header[8] = {0x864ab572u, 0, 32, 0, glyphs, height, height, width};
    std::ofstream out(argv[4], std::ios::binary);
    out.write(reinterpret_cast<const char*>(header), sizeof header);
    for (uint8_t b : data) {
        const uint8_t row = b & mask;
        out.write(reinterpret_cast<const char*>(&row), 1);
    }
    if (!out) {
        std::cerr << "can't write " << argv[4] << "\n";
        return 1;
    }
    std::printf("%s: %u glyphs, %ux%u\n", argv[4], glyphs, width, height);
    return 0;
}
