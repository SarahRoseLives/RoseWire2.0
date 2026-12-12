#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace rw {

// Decode a common image format into tightly packed RGBA pixels. Returns false
// for unsupported/corrupt images or images that are unreasonably large.
bool loadImageRGBA(const std::string& path, std::vector<uint8_t>& rgba, int& width,
                   int& height, std::string& err);

} // namespace rw
