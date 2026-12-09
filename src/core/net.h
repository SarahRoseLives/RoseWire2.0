#pragma once
#include <cstdint>
#include <string>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#ifndef poll
#define poll WSAPoll
#endif
#else
#include <poll.h>
using SOCKET = int;
#endif

namespace rw {

bool setNonBlocking(int fd);
bool setBlocking(int fd);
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
int socketLastError();
bool socketWouldBlock(int code);
bool socketInterrupted(int code);

// Socket close wrapper: close() on POSIX, closesocket() on Windows.
void closeSocket(int fd);

// Wake-pipe abstraction. POSIX uses a pipe; Windows uses connected UDP sockets.
int createWakePair(int fds[2]);
void wakeSignal(int fd);
void drainWake(int fd);
void closeWakePair(int fds[2]);

} // namespace rw
