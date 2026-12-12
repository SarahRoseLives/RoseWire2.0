cmake_minimum_required(VERSION 3.20)
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/VERSION" RW_VERSION LIMIT_COUNT 1)
project(RoseWire VERSION ${RW_VERSION} LANGUAGES CXX C)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/VERSION")
configure_file("${CMAKE_CURRENT_SOURCE_DIR}/src/core/version.h.in"
  "${CMAKE_CURRENT_BINARY_DIR}/generated/rosewire_version.h" @ONLY)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "" FORCE)
endif()

add_compile_options(-Wall -Wextra -Wno-unused-parameter)

option(ROSEWIRE_BUILD_GUI "Build the Dear ImGui desktop client" ON)
option(ROSEWIRE_BUILD_TESTS "Build integration and load test binaries" ON)

find_package(Threads REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(LibDataChannel CONFIG REQUIRED)
if(WIN32)
  find_package(CURL CONFIG REQUIRED)
  find_package(unofficial-sodium CONFIG QUIET)
  if(unofficial-sodium_FOUND)
    set(SODIUM_TARGET unofficial-sodium::sodium)
  else()
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(SODIUM REQUIRED IMPORTED_TARGET libsodium)
    set(SODIUM_TARGET PkgConfig::SODIUM)
  endif()
else()
  find_package(PkgConfig REQUIRED)
  find_package(CURL REQUIRED)
  pkg_check_modules(SODIUM REQUIRED IMPORTED_TARGET libsodium)
  set(SODIUM_TARGET PkgConfig::SODIUM)
endif()

# ---------------------------------------------------------------------------
# Dear ImGui (docking branch, vendored) — only needed for the desktop client
# ---------------------------------------------------------------------------
if(ROSEWIRE_BUILD_GUI)
  if(WIN32)
    find_package(glfw3 CONFIG REQUIRED)
    set(GLFW_TARGET glfw)
  else()
    pkg_check_modules(GLFW REQUIRED IMPORTED_TARGET glfw3)
    set(GLFW_TARGET PkgConfig::GLFW)
  endif()
  find_package(OpenGL REQUIRED)

  set(IMGUI_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/imgui)
  add_library(imgui STATIC
    ${IMGUI_DIR}/imgui.cpp
    ${IMGUI_DIR}/imgui_draw.cpp
    ${IMGUI_DIR}/imgui_tables.cpp
    ${IMGUI_DIR}/imgui_widgets.cpp
    ${IMGUI_DIR}/imgui_demo.cpp
    ${IMGUI_DIR}/backends/imgui_impl_glfw.cpp
    ${IMGUI_DIR}/backends/imgui_impl_opengl3.cpp
  )
  target_include_directories(imgui PUBLIC ${IMGUI_DIR} ${IMGUI_DIR}/backends)
  target_link_libraries(imgui PUBLIC ${GLFW_TARGET} OpenGL::GL)
  target_compile_definitions(imgui PUBLIC IMGUI_DEFINE_MATH_OPERATORS)
endif()

# ---------------------------------------------------------------------------
# Shared core (protocol, crypto, transport, file index)
# ---------------------------------------------------------------------------
add_library(rosewire_core STATIC
  src/core/crypto.cpp
  src/core/channel.cpp
  src/core/protocol.cpp
  src/core/util.cpp
  src/core/net.cpp
  src/core/fileshare.cpp
  src/client/ca_bundle_data.cpp
)
target_include_directories(rosewire_core PUBLIC src ${CMAKE_CURRENT_BINARY_DIR}/generated)
target_link_libraries(rosewire_core PUBLIC ${SODIUM_TARGET} OpenSSL::SSL OpenSSL::Crypto Threads::Threads)
if(WIN32)
  target_link_libraries(rosewire_core PUBLIC ws2_32 crypt32)
endif()

# ---------------------------------------------------------------------------
# Account/control-plane client (usable by GUI and headless tools)
# ---------------------------------------------------------------------------
add_library(rosewire_account STATIC src/client/account.cpp)
target_include_directories(rosewire_account PUBLIC src third_party)
target_link_libraries(rosewire_account PUBLIC rosewire_core CURL::libcurl Threads::Threads)

# ---------------------------------------------------------------------------
# Client engine (headless-capable: no ImGui/GLFW here)
# ---------------------------------------------------------------------------
add_library(rosewire_client_core STATIC
  src/client/network.cpp
  src/client/webrtc.cpp
  src/client/hosted_room.cpp
  src/client/channel_manager.cpp
  src/client/mesh.cpp
)
target_include_directories(rosewire_client_core PUBLIC src third_party)
target_link_libraries(rosewire_client_core PUBLIC rosewire_core LibDataChannel::LibDataChannel)

# ---------------------------------------------------------------------------
# Bootstrap server
# ---------------------------------------------------------------------------
add_executable(rosewire-bootstrap
  src/server/main.cpp
  src/server/bootstrap.cpp
  src/server/account_verifier.cpp
)
target_include_directories(rosewire-bootstrap PRIVATE third_party)
target_link_libraries(rosewire-bootstrap PRIVATE rosewire_core CURL::libcurl)

# ---------------------------------------------------------------------------
# Headless peer (for servers/VPS NAT testing)
# ---------------------------------------------------------------------------
add_executable(rosewire-headless src/headless/main.cpp)
target_link_libraries(rosewire-headless PRIVATE rosewire_client_core rosewire_account)

# ---------------------------------------------------------------------------
# Desktop client (Dear ImGui)
# ---------------------------------------------------------------------------
if(ROSEWIRE_BUILD_GUI)
  add_executable(rosewire
    src/client/main.cpp
    src/client/app.cpp
    src/client/admin_ui.cpp
    src/client/auth_ui.cpp
    src/client/image_loader.cpp
    src/client/theme.cpp
    src/client/updater.cpp
    src/client/update_ui.cpp
  )
  target_link_libraries(rosewire PRIVATE rosewire_client_core rosewire_account imgui ${GLFW_TARGET} OpenGL::GL)
  install(TARGETS rosewire RUNTIME DESTINATION bin)
endif()

install(TARGETS rosewire-bootstrap rosewire-headless RUNTIME DESTINATION bin)

if(WIN32 AND EXISTS ${CMAKE_SOURCE_DIR}/deploy/windows/cacert.pem)
  foreach(tgt rosewire rosewire-headless)
    if(TARGET ${tgt})
      add_custom_command(TARGET ${tgt} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_SOURCE_DIR}/deploy/windows/cacert.pem
          $<TARGET_FILE_DIR:${tgt}>/cacert.pem)
    endif()
  endforeach()
endif()

# ---------------------------------------------------------------------------
# Tests / smoke harness
# ---------------------------------------------------------------------------
if(ROSEWIRE_BUILD_TESTS)
add_executable(rosewire-selftest tests/selftest.cpp)
target_link_libraries(rosewire-selftest PRIVATE rosewire_core)

add_executable(rosewire-nettest tests/nettest.cpp)
target_link_libraries(rosewire-nettest PRIVATE rosewire_client_core)

add_executable(rosewire-relaytest tests/relaytest.cpp)
target_link_libraries(rosewire-relaytest PRIVATE rosewire_client_core)

add_executable(rosewire-channeltest tests/channeltest.cpp)
target_link_libraries(rosewire-channeltest PRIVATE rosewire_client_core)

add_executable(rosewire-bigfiletest tests/bigfiletest.cpp)
target_link_libraries(rosewire-bigfiletest PRIVATE rosewire_client_core)

add_executable(rosewire-channelsharetest tests/channelsharetest.cpp)
target_link_libraries(rosewire-channelsharetest PRIVATE rosewire_client_core)

add_executable(rosewire-meshtest tests/meshtest.cpp)
target_link_libraries(rosewire-meshtest PRIVATE rosewire_client_core)

add_executable(rosewire-automeshtest tests/automeshtest.cpp)
target_link_libraries(rosewire-automeshtest PRIVATE rosewire_client_core)

add_executable(rosewire-loadtest tests/loadtest.cpp)
target_link_libraries(rosewire-loadtest PRIVATE rosewire_client_core rosewire_account)

add_executable(rosewire-transferloadtest tests/transferloadtest.cpp)
target_link_libraries(rosewire-transferloadtest PRIVATE rosewire_client_core)

add_executable(rosewire-updatetest tests/updatetest.cpp src/client/updater.cpp)
target_link_libraries(rosewire-updatetest PRIVATE rosewire_account)

add_executable(rosewire-dmtest tests/dmtest.cpp)
target_link_libraries(rosewire-dmtest PRIVATE rosewire_client_core)

# Requires a running control service; run manually or against deploy/compose.yaml.
add_executable(rosewire-accounttest tests/accounttest.cpp)
target_link_libraries(rosewire-accounttest PRIVATE rosewire_account)

# Requires a running control service with the hosted-room WebSocket.
add_executable(rosewire-hostedroomtest tests/hostedroomtest.cpp)
target_link_libraries(rosewire-hostedroomtest PRIVATE rosewire_account rosewire_client_core)

# Requires a running account service and account-bound bootstrap.
add_executable(rosewire-hostednettest tests/hostednettest.cpp)
target_link_libraries(rosewire-hostednettest PRIVATE rosewire_account rosewire_client_core)

enable_testing()
add_test(NAME selftest COMMAND rosewire-selftest)
add_test(NAME nettest COMMAND rosewire-nettest)
add_test(NAME relaytest COMMAND rosewire-relaytest)
add_test(NAME channeltest COMMAND rosewire-channeltest)
add_test(NAME bigfiletest COMMAND rosewire-bigfiletest)
add_test(NAME channelsharetest COMMAND rosewire-channelsharetest)
add_test(NAME meshtest COMMAND rosewire-meshtest)
add_test(NAME automeshtest COMMAND rosewire-automeshtest)
add_test(NAME dmtest COMMAND rosewire-dmtest)
set_tests_properties(nettest PROPERTIES TIMEOUT 120)
set_tests_properties(relaytest PROPERTIES TIMEOUT 150)
set_tests_properties(channeltest PROPERTIES TIMEOUT 150)
set_tests_properties(bigfiletest PROPERTIES TIMEOUT 120)
set_tests_properties(channelsharetest PROPERTIES TIMEOUT 120)
set_tests_properties(meshtest PROPERTIES TIMEOUT 120)
set_tests_properties(automeshtest PROPERTIES TIMEOUT 120)
set_tests_properties(dmtest PROPERTIES TIMEOUT 60)
endif()
