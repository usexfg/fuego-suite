// Copyright (c) 2017-2026 Fuego Developers

// Loopback socket calls for the scripted-server tests, the same on Linux, macOS and Windows.

#pragma once

#include <cstddef>
#include <cstdint>
#include <csignal>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace TestSockets {

#ifdef _WIN32
using Sock = SOCKET;
const Sock kInvalidSock = INVALID_SOCKET;
using AddressLength = int;
#else
using Sock = int;
const Sock kInvalidSock = -1;
using AddressLength = socklen_t;
#endif

struct Startup {
  Startup() {
#ifdef _WIN32
    WSADATA data;
    ::WSAStartup(MAKEWORD(2, 2), &data);
#else
    std::signal(SIGPIPE, SIG_IGN);
#endif
  }
  ~Startup() {
#ifdef _WIN32
    ::WSACleanup();
#endif
  }
};

inline void closeSock(Sock sock) {
#ifdef _WIN32
  ::closesocket(sock);
#else
  ::close(sock);
#endif
}

inline void setNonBlocking(Sock sock) {
#ifdef _WIN32
  u_long enable = 1;
  ::ioctlsocket(sock, FIONBIO, &enable);
#else
  const int flags = ::fcntl(sock, F_GETFL, 0);
  ::fcntl(sock, F_SETFL, flags | O_NONBLOCK);
#endif
}

inline long long sendNoSignal(Sock sock, const char* data, size_t size) {
#ifdef MSG_NOSIGNAL
  const int flags = MSG_NOSIGNAL;
#else
  const int flags = 0;
#endif
#ifdef _WIN32
  return ::send(sock, data, static_cast<int>(size), flags);
#else
  return ::send(sock, data, size, flags);
#endif
}

inline long long receiveSome(Sock sock, char* buffer, size_t size) {
#ifdef _WIN32
  return ::recv(sock, buffer, static_cast<int>(size), 0);
#else
  return ::recv(sock, buffer, size, 0);
#endif
}

}  // namespace TestSockets
