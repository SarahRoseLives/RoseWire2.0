#pragma once

namespace rw {
// Public half of the offline RoseWire update-signing key. Keep the private
// key offline; rotating this key requires shipping a client update first.
inline constexpr const char* kUpdatePublicKeyHex =
    "660cc17bdecb29910f78b7bac8b6e0827153190552e9b578558fc5115e047579";
} // namespace rw
