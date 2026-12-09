#pragma once
namespace rw {
// Public CA roots embedded for Windows builds. The generated data is kept in
// ca_bundle_data.cpp so Windows TLS/HTTPS does not depend on an external file.
const char* embeddedCaBundlePem();
} // namespace rw
