#pragma once

#include "core/protocol.hpp"
#include "platform/interfaces.hpp"

#include <algorithm>
#include <array>

namespace lanremote::test {

inline ClipboardContent pngImage() {
    // 1 x 1 RGBA PNG.
    return {std::string(clipboardPngMime),
        {137,80,78,71,13,10,26,10,0,0,0,13,73,72,68,82,0,0,0,1,0,0,0,1,8,6,0,0,0,31,21,196,137,
         0,0,0,13,73,68,65,84,120,156,99,248,207,192,240,31,0,5,0,1,255,137,153,61,29,0,0,0,0,73,69,78,68,174,66,96,130}};
}

inline ClipboardContent largePng(std::uint8_t filler = 'x') {
    // Add a valid ancillary tEXt chunk before IEND, keeping this fixture dependency-free.
    auto png = pngImage();
    std::vector<std::uint8_t> text(400 * 1024 - png.data.size() - 12, filler);
    const std::array<std::uint8_t, 5> keyword{'N', 'o', 't', 'e', 0};
    std::ranges::copy(keyword, text.begin());
    std::vector<std::uint8_t> chunk;
    const auto appendWord = [&](std::uint32_t value) {
        for (const unsigned shift : {24u, 16u, 8u, 0u}) {
            chunk.push_back(static_cast<std::uint8_t>(value >> shift));
        }
    };
    appendWord(static_cast<std::uint32_t>(text.size()));
    chunk.insert(chunk.end(), {'t', 'E', 'X', 't'});
    chunk.insert(chunk.end(), text.begin(), text.end());
    std::uint32_t crc = 0xffffffffu;
    for (std::size_t i = 4; i < chunk.size(); ++i) {
        crc ^= chunk[i];
        for (unsigned bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ ((crc & 1) != 0 ? 0xedb88320u : 0u);
        }
    }
    appendWord(~crc);
    png.data.insert(png.data.end() - 12, chunk.begin(), chunk.end());
    return png;
}

} // namespace lanremote::test
