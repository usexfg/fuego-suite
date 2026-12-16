// Copyright (c) 2017-2026 Fuego Developers
//
// TCP JSON-RPC client for the Electrum protocol.

#include "SwapDaemon/Spv/ElectrumConnection.h"

#include "Common/JsonValue.h"

#include "Common/WinCompat.h"

#include <cerrno>
#include <cstring>
#ifndef _WIN32
#include <fcntl.h>
#include <poll.h>
#include <sys/types.h>
#endif

#include <sstream>

namespace XfgSwap {

namespace {

void setSocketNonBlocking(int fd, bool nonBlocking) {
#ifdef _WIN32
  u_long mode = nonBlocking ? 1 : 0;
  ioctlsocket(static_cast<SOCKET>(fd), FIONBIO, &mode);
#else
  const int flags = fcntl(fd, F_GETFL, 0);
  fcntl(fd, F_SETFL, nonBlocking ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK));
#endif
}

bool connectIsInProgress() {
#ifdef _WIN32
  return WSAGetLastError() == WSAEWOULDBLOCK;
#else
  return errno == EINPROGRESS;
#endif
}

int waitUntilWritable(int fd, int timeoutMs) {
#ifdef _WIN32
  WSAPOLLFD pfd {};
  pfd.fd = static_cast<SOCKET>(fd);
  pfd.events = POLLOUT;
  return WSAPoll(&pfd, 1, timeoutMs);
#else
  struct pollfd pfd {};
  pfd.fd = fd;
  pfd.events = POLLOUT;
  return poll(&pfd, 1, timeoutMs);
#endif
}

void setSocketTimeouts(int fd, int seconds) {
#ifdef _WIN32
  const DWORD timeoutMs = static_cast<DWORD>(seconds) * 1000;
  setsockopt(static_cast<SOCKET>(fd), SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));
  setsockopt(static_cast<SOCKET>(fd), SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));
#else
  struct timeval tv {};
  tv.tv_sec = seconds;
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif
}

}  // namespace

ElectrumConnection::ElectrumConnection() {}

ElectrumConnection::~ElectrumConnection() {
  disconnect();
}

bool ElectrumConnection::connect(const std::string& host, uint16_t port) {
  disconnect();

  struct addrinfo hints {};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_protocol = IPPROTO_TCP;

  std::string portStr = std::to_string(port);
  struct addrinfo* res = nullptr;
  int rc = getaddrinfo(host.c_str(), portStr.c_str(), &hints, &res);
  if (rc != 0 || !res) {
    return false;
  }

  m_fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
  if (m_fd < 0) {
    freeaddrinfo(res);
    return false;
  }

  setSocketNonBlocking(m_fd, true);

  rc = ::connect(m_fd, res->ai_addr, static_cast<int>(res->ai_addrlen));
  freeaddrinfo(res);

  if (rc < 0 && !connectIsInProgress()) {
    ::close(m_fd);
    m_fd = -1;
    return false;
  }

  if (rc < 0) {
    int pollRc = waitUntilWritable(m_fd, static_cast<int>(m_connectTimeout * 1000));
    if (pollRc <= 0) {
      ::close(m_fd);
      m_fd = -1;
      return false;
    }
    int sockErr = 0;
    socklen_t errLen = sizeof(sockErr);
    getsockopt(m_fd, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&sockErr), &errLen);
    if (sockErr != 0) {
      ::close(m_fd);
      m_fd = -1;
      return false;
    }
  }

  setSocketNonBlocking(m_fd, false);
  setSocketTimeouts(m_fd, static_cast<int>(m_readTimeout));

  return true;
}

void ElectrumConnection::disconnect() {
  if (m_fd >= 0) {
    ::shutdown(m_fd, SHUT_RDWR);
    ::close(m_fd);
    m_fd = -1;
  }
}

bool ElectrumConnection::isConnected() const {
  return m_fd >= 0;
}

std::string ElectrumConnection::call(const std::string& method, const std::string& paramsJson) {
  if (m_fd < 0) {
    return "";
  }

  ++m_callId;

  // Build JSON-RPC request
  std::ostringstream req;
  req << "{\"jsonrpc\":\"2.0\",\"id\":" << m_callId
      << ",\"method\":\"" << method << "\""
      << ",\"params\":" << paramsJson << "}\n";

  std::string request = req.str();

  // Send request
  size_t sent = 0;
  while (sent < request.size()) {
    const int n = ::send(m_fd, request.data() + sent, static_cast<int>(request.size() - sent), MSG_NOSIGNAL);
    if (n < 0) {
      return "";
    }
    sent += static_cast<size_t>(n);
  }

  // Read response until newline (with 1MB size limit to prevent OOM)
  static constexpr size_t MAX_RESPONSE_SIZE = 1024 * 1024;
  std::string response;
  while (true) {
    char buf[4096];
    const int n = ::recv(m_fd, buf, static_cast<int>(sizeof(buf) - 1), 0);
    if (n < 0) {
      return "";
    }
    if (n == 0) {
      // Connection closed
      return "";
    }
    buf[n] = '\0';
    response.append(buf, static_cast<size_t>(n));
    if (response.size() > MAX_RESPONSE_SIZE) {
      return "";
    }

    // Check if we have a complete line
    auto nl = response.find('\n');
    if (nl != std::string::npos) {
      response.resize(nl);
      break;
    }
  }

  // Parse JSON response
  try {
    Common::JsonValue json = Common::JsonValue::fromString(response);

    if (!json.contains("result")) {
      return "";
    }

    const auto& result = json("result");
    if (result.isString()) {
      return result.getString();
    }

    // For non-string results (objects, arrays, etc.), re-serialize
    return result.toString();
  } catch (...) {
    return "";
  }
}

void ElectrumConnection::setConnectTimeout(uint32_t seconds) {
  m_connectTimeout = seconds;
}

void ElectrumConnection::setReadTimeout(uint32_t seconds) {
  m_readTimeout = seconds;
}

} // namespace XfgSwap
