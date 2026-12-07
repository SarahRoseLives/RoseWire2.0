#include "core/net.h"

#include <cerrno>
#include <cstring>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

namespace rw {

bool setNonBlocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return false;
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}
bool setReuseAddr(int fd) {
    int one = 1;
    return setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) == 0;
}
bool setNoDelay(int fd) {
    int one = 1;
    return setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one) == 0;
}
bool setKeepAlive(int fd) {
    int one = 1;
    return setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof one) == 0;
}

std::string lastSocketError() { return std::strerror(errno); }

int startConnect(const std::string& host, uint16_t port, std::string& err) {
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
        int r = connect(fd, ai->ai_addr, ai->ai_addrlen);
        if (r == 0) {
            freeaddrinfo(res);
            return fd;
        }
        if (errno == EINPROGRESS) {
            freeaddrinfo(res);
            return fd;
        }
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    err = "connect failed";
    return -1;
}

int finishConnect(int fd) {
    int soErr = 0;
    socklen_t len = sizeof soErr;
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soErr, &len) < 0) return -1;
    if (soErr != 0) {
        errno = soErr;
        return -1;
    }
    return 1;
}

int createListener(const std::string& host, uint16_t port, std::string& err) {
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
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;
        setReuseAddr(fd);
        setNonBlocking(fd);
        if (bind(fd, ai->ai_addr, ai->ai_addrlen) == 0 && listen(fd, 64) == 0) {
            freeaddrinfo(res);
            return fd;
        }
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    err = std::string("bind/listen failed: ") + std::strerror(errno);
    return -1;
}

int acceptConn(int listenFd, std::string& peerIp, uint16_t& peerPort) {
    struct sockaddr_storage ss {};
    socklen_t slen = sizeof ss;
    int fd = accept(listenFd, reinterpret_cast<struct sockaddr*>(&ss), &slen);
    if (fd < 0) return -1;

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

} // namespace rw
