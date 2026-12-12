#include "client/image_loader.h"

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_ONLY_BMP
#define STBI_ONLY_GIF
#include "stb/stb_image.h"

namespace rw {

bool loadImageRGBA(const std::string& path, std::vector<uint8_t>& rgba, int& width,
                   int& height, std::string& err) {
    rgba.clear();
    width = height = 0;

    int w = 0, h = 0, channels = 0;
    if (!stbi_info(path.c_str(), &w, &h, &channels)) {
        err = "unsupported image format";
        return false;
    }
    if (w <= 0 || h <= 0 || w > 8192 || h > 8192 ||
        uint64_t(w) * uint64_t(h) > 32ull * 1024ull * 1024ull) {
        err = "image dimensions are too large";
        return false;
    }

    stbi_uc* pixels = stbi_load(path.c_str(), &w, &h, &channels, 4);
    if (!pixels) {
        err = stbi_failure_reason() ? stbi_failure_reason() : "image decode failed";
        return false;
    }
    width = w;
    height = h;
    rgba.assign(pixels, pixels + size_t(w) * size_t(h) * 4);
    stbi_image_free(pixels);
    return true;
}

} // namespace rw
