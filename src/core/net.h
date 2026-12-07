#pragma once
#include <cstdint>
#include <string>

namespace rw {

bool setNonBlocking(int fd);
bool setReuseAddr(int fd);
bool setNoDelay(int fd);
bool setKeepAlive(int fd);

// Resolve host:port and start a non-blocking connect. Returns the socket in
// connecting state, or -1 on immediate failure.
int startConnect(const std::string& host, uint16_t port, std::string& err);

// 1 = connected, 0 = still connecting, -1 = failed (errno set).
int finishConnect(int fd);

// Create a listening socket bound to host (empty = all interfaces). If port is
// 0 the OS picks one; use localPort() to discover it. Returns -1 on error.
int createListener(const std::string& host, uint16_t port, std::string& err);

int acceptConn(int listenFd, std::string& peerIp, uint16_t& peerPort);
uint16_t localPort(int fd);

bool parseHostPort(const std::string& text, std::string& host, uint16_t& port,
                   uint16_t defaultPort);

std::string lastSocketError();

} // namespace rw
