#include "core/net.h"

#include <cerrno>
#include <cstring>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace rw {

#ifndef _WIN32
using SOCKET = int;
#endif

#ifdef _WIN32
static void initWinsock() {
    static bool initialized = false;
    if (!initialized) {
        WSADATA data{};
        WSAStartup(MAKEWORD(2, 2), &data);
        initialized = true;
    }
}
static int socketError() { return WSAGetLastError(); }
static bool wouldBlock(int e) { return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS; }
#else
static void initWinsock() {}
static int socketError() { return errno; }
static bool wouldBlock(int e) { return e == EAGAIN || e == EWOULDBLOCK || e == EINPROGRESS; }
#endif

bool setNonBlocking(int fd) {
#ifdef _WIN32
    u_long mode = 1;
    return ioctlsocket((SOCKET)fd, FIONBIO, &mode) == 0;
#else
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return false;
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
#endif
}

bool setBlocking(int fd) {
#ifdef _WIN32
    u_long mode = 0;
    return ioctlsocket((SOCKET)fd, FIONBIO, &mode) == 0;
#else
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return false;
    return fcntl(fd, F_SETFL, flags & ~O_NONBLOCK) == 0;
#endif
}
bool setReuseAddr(int fd) {
    int one = 1;
#ifdef _WIN32
    return setsockopt((SOCKET)fd, SOL_SOCKET, SO_REUSEADDR, (const char*)&one, sizeof one) == 0;
#else
    return setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) == 0;
#endif
}
bool setNoDelay(int fd) {
    int one = 1;
#ifdef _WIN32
    return setsockopt((SOCKET)fd, IPPROTO_TCP, TCP_NODELAY, (const char*)&one, sizeof one) == 0;
#else
    return setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one) == 0;
#endif
}
bool setKeepAlive(int fd) {
    int one = 1;
#ifdef _WIN32
    return setsockopt((SOCKET)fd, SOL_SOCKET, SO_KEEPALIVE, (const char*)&one, sizeof one) == 0;
#else
    return setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof one) == 0;
#endif
}

std::string lastSocketError() {
#ifdef _WIN32
    return "Winsock error " + std::to_string(WSAGetLastError());
#else
    return std::strerror(errno);
#endif
}

int socketLastError() { return socketError(); }
bool socketWouldBlock(int code) { return wouldBlock(code); }
bool socketInterrupted(int code) {
#ifdef _WIN32
    return code == WSAEINTR;
#else
    return code == EINTR;
#endif
}

int startConnect(const std::string& host, uint16_t port, std::string& err) {
    initWinsock();
    struct addrinfo hints {};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    struct addrinfo* res = nullptr;
    std::string portStr = std::to_string(port);
    int rc = getaddrinfo(host.c_str(), portStr.c_str(), &hints, &res);
    if (rc != 0) {
        err = gai_strerror(rc);
        return -1;
    }

    int fd = -1;
    for (struct addrinfo* ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;
        setNonBlocking(fd);
        setNoDelay(fd);
        setKeepAlive(fd);
        int r = connect((SOCKET)fd, ai->ai_addr, int(ai->ai_addrlen));
        if (r == 0) {
            freeaddrinfo(res);
            return fd;
        }
        if (wouldBlock(socketError())) {
            freeaddrinfo(res);
            return fd;
        }
        closeSocket(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    err = "connect failed";
    return -1;
}

int finishConnect(int fd) {
    int soErr = 0;
#ifdef _WIN32
    int len = sizeof soErr;
    if (getsockopt((SOCKET)fd, SOL_SOCKET, SO_ERROR, (char*)&soErr, &len) != 0) return -1;
    if (soErr != 0) return -1;
#else
    socklen_t len = sizeof soErr;
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soErr, &len) < 0) return -1;
    if (soErr != 0) {
        errno = soErr;
        return -1;
    }
#endif
    // SO_ERROR is 0 both for an established connection and for a non-blocking
    // connect still in progress (getpeername can also succeed prematurely on
    // Windows). Only writability proves the handshake completed. Returning 0
    // keeps the connection pending so the poll loop retries; otherwise Windows
    // reports WSAENOTCONN when SSL/send touches a still-connecting socket.
    // poll() has no FD_SETSIZE limit. select() overflows its fd_set once a
    // process has more than 1024 descriptors open, which happens quickly in
    // multi-client load tests.
    struct pollfd pfd {};
    pfd.fd = (SOCKET)fd;
    pfd.events = POLLOUT;
    int sel = poll(&pfd, 1, 0);
    if (sel == 0) return 0;
    if (sel < 0) {
#ifdef _WIN32
        return WSAGetLastError() == WSAEINTR ? 0 : -1;
#else
        return errno == EINTR ? 0 : -1;
#endif
    }
    if (!(pfd.revents & (POLLOUT | POLLERR | POLLHUP))) return 0;
    // Re-check after writability so a connection that failed while pending is
    // not mistaken for a success.
#ifdef _WIN32
    len = sizeof soErr;
    if (getsockopt((SOCKET)fd, SOL_SOCKET, SO_ERROR, (char*)&soErr, &len) != 0) return -1;
#else
    len = sizeof soErr;
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soErr, &len) < 0) return -1;
#endif
    if (soErr != 0) {
#ifndef _WIN32
        errno = soErr;
#endif
        return -1;
    }
    return 1;
}

int createListener(const std::string& host, uint16_t port, std::string& err) {
    initWinsock();
    struct addrinfo hints {};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    hints.ai_flags = AI_PASSIVE;

    struct addrinfo* res = nullptr;
    std::string portStr = std::to_string(port);
    const char* node = host.empty() ? nullptr : host.c_str();
    int rc = getaddrinfo(node, portStr.c_str(), &hints, &res);
    if (rc != 0) {
        err = gai_strerror(rc);
        return -1;
    }

    int fd = -1;
    for (struct addrinfo* ai = res; ai; ai = ai->ai_next) {
#ifdef _WIN32
        SOCKET sock = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (sock == INVALID_SOCKET) continue;
        fd = (int)sock;
#else
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;
#endif
        setReuseAddr(fd);
        setNonBlocking(fd);
        if (bind((SOCKET)fd, ai->ai_addr, int(ai->ai_addrlen)) == 0 && listen((SOCKET)fd, 64) == 0) {
            freeaddrinfo(res);
            return fd;
        }
        closeSocket(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    err = std::string("bind/listen failed: ") + lastSocketError();
    return -1;
}

int acceptConn(int listenFd, std::string& peerIp, uint16_t& peerPort) {
    struct sockaddr_storage ss {};
#ifdef _WIN32
    int slen = sizeof ss;
    SOCKET sock = accept((SOCKET)listenFd, reinterpret_cast<struct sockaddr*>(&ss), &slen);
    if (sock == INVALID_SOCKET) return -1;
    int fd = (int)sock;
#else
    socklen_t slen = sizeof ss;
    int fd = accept(listenFd, reinterpret_cast<struct sockaddr*>(&ss), &slen);
    if (fd < 0) return -1;
#endif

    char host[NI_MAXHOST] = {0};
    char serv[NI_MAXSERV] = {0};
    if (getnameinfo(reinterpret_cast<struct sockaddr*>(&ss), slen, host, sizeof host, serv,
                    sizeof serv, NI_NUMERICHOST | NI_NUMERICSERV) == 0) {
        peerIp = host;
        peerPort = uint16_t(std::atoi(serv));
    }
    setNonBlocking(fd);
    setNoDelay(fd);
    setKeepAlive(fd);
    return fd;
}

uint16_t localPort(int fd) {
    struct sockaddr_storage ss {};
    socklen_t slen = sizeof ss;
    if (getsockname(fd, reinterpret_cast<struct sockaddr*>(&ss), &slen) != 0) return 0;
    if (ss.ss_family == AF_INET) {
        return ntohs(reinterpret_cast<struct sockaddr_in*>(&ss)->sin_port);
    }
    if (ss.ss_family == AF_INET6) {
        return ntohs(reinterpret_cast<struct sockaddr_in6*>(&ss)->sin6_port);
    }
    return 0;
}

bool parseHostPort(const std::string& text, std::string& host, uint16_t& port,
                   uint16_t defaultPort) {
    host = text;
    port = defaultPort;
    if (text.empty()) return false;
    if (text.front() == '[') {
        // [ipv6]:port
        auto close = text.find(']');
        if (close == std::string::npos) return false;
        host = text.substr(1, close - 1);
        if (close + 1 < text.size() && text[close + 1] == ':') {
            port = uint16_t(std::atoi(text.c_str() + close + 2));
        }
        return true;
    }
    auto colon = text.rfind(':');
    if (colon != std::string::npos && text.find(':') == colon) {
        host = text.substr(0, colon);
        port = uint16_t(std::atoi(text.c_str() + colon + 1));
    }
    return !host.empty();
}

void closeSocket(int fd) {
#ifdef _WIN32
    if (fd >= 0) closesocket((SOCKET)fd);
#else
    if (fd >= 0) close(fd);
#endif
}

#ifdef _WIN32
int createWakePair(int fds[2]) {
    initWinsock();
    SOCKET a = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    SOCKET b = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (a == INVALID_SOCKET || b == INVALID_SOCKET) {
        if (a != INVALID_SOCKET) closesocket(a);
        if (b != INVALID_SOCKET) closesocket(b);
        return -1;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (bind(a, (sockaddr*)&addr, sizeof addr) != 0 ||
        bind(b, (sockaddr*)&addr, sizeof addr) != 0) {
        closesocket(a);
        closesocket(b);
        return -1;
    }
    int alen = sizeof addr;
    sockaddr_in aAddr{}, bAddr{};
    if (getsockname(a, (sockaddr*)&aAddr, &alen) != 0) { closesocket(a); closesocket(b); return -1; }
    alen = sizeof addr;
    if (getsockname(b, (sockaddr*)&bAddr, &alen) != 0) { closesocket(a); closesocket(b); return -1; }
    if (connect(a, (sockaddr*)&bAddr, sizeof bAddr) != 0 ||
        connect(b, (sockaddr*)&aAddr, sizeof aAddr) != 0) {
        closesocket(a); closesocket(b); return -1;
    }
    fds[0] = (int)a;
    fds[1] = (int)b;
    setNonBlocking(fds[0]);
    setNonBlocking(fds[1]);
    return 0;
}
void wakeSignal(int fd) {
    if (fd < 0) return;
    char b = 1;
    send((SOCKET)fd, &b, 1, 0);
}
void drainWake(int fd) {
    if (fd < 0) return;
    char buf[64];
    for (;;) {
        int n = recv((SOCKET)fd, buf, sizeof buf, 0);
        if (n <= 0) break;
    }
}
void closeWakePair(int fds[2]) {
    if (fds[0] >= 0) closesocket((SOCKET)fds[0]);
    if (fds[1] >= 0) closesocket((SOCKET)fds[1]);
    fds[0] = fds[1] = -1;
}
#else
int createWakePair(int fds[2]) {
    if (pipe(fds) != 0) return -1;
    setNonBlocking(fds[0]);
    setNonBlocking(fds[1]);
    return 0;
}
void wakeSignal(int fd) {
    if (fd < 0) return;
    char b = 1;
    (void)!write(fd, &b, 1);
}
void drainWake(int fd) {
    if (fd < 0) return;
    char buf[64];
    while (read(fd, buf, sizeof buf) > 0) {}
}
void closeWakePair(int fds[2]) {
    if (fds[0] >= 0) close(fds[0]);
    if (fds[1] >= 0) close(fds[1]);
    fds[0] = fds[1] = -1;
}
#endif

} // namespace rw
