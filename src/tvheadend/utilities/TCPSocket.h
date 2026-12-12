/*
 *  Copyright (C) 2005-2021 Team Kodi (https://kodi.tv)
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSE.md for more information.
 */

#pragma once

#include "kissnet/kissnet.hpp"

#include <atomic>
#include <memory>
#include <mutex>
#include <string>

namespace tvheadend
{
namespace utilities
{

/// TLS settings of a connection (HTSP over TLS)
struct TlsConfig
{
  bool enabled = false;
  bool verify = true; ///< verify the certificate chain and the host name (SAN / CN, IP SANs)
  /// PEM file with the trusted certificate(s) (self-signed server or private CA). If set it is the only trust
  /// anchor; a server certificate in it is trusted without its issuer (partial chain). Empty: the CA bundle.
  std::string trustedPem;
  /// CA bundle used without trustedPem: SSL_CERT_FILE / SSL_CERT_DIR if set, else this file (Kodi's
  /// special://xbmc/system/certs/cacert.pem), else the system bundles
  std::string caBundle;
};

class TCPSocket
{
public:
  TCPSocket() = delete;
  TCPSocket(const std::string& host, uint16_t port, const TlsConfig& tls = TlsConfig());

  virtual ~TCPSocket();

  bool Open(uint64_t iTimeoutMs = 0);

  void Shutdown();

  void Close();

  int64_t Read(void* data, int64_t len, uint64_t iTimeoutMs = 0);

  int64_t Write(void* data, int64_t len);

  /// Reason of the last failed Open() (TLS handshake / certificate verification), empty if not TLS related
  std::string GetLastError() const;
  /// the last Open() failed because of the TLS handshake or the certificate verification (not the TCP connect)
  bool IsTlsError() const { return m_tlsError; }

private:
  bool TlsHandshake(int fd, uint64_t iTimeoutMs);
  int64_t TlsRead(void* data, int64_t len, uint64_t iTimeoutMs);
  int64_t TlsWrite(const void* data, int64_t len);
  void TlsFree();
  bool WaitFd(int fd, short events, int timeoutMs);

  std::shared_ptr<kissnet::tcp_socket> GetSocket(bool bCreate = false);
  void ResetSocket();

  const kissnet::endpoint m_endpoint;
  std::shared_ptr<kissnet::tcp_socket> m_socket;
  std::recursive_mutex m_mutex;

  const std::string m_host;
  const TlsConfig m_tlsCfg;
  void* m_ssl = nullptr; ///< SSL*
  void* m_sslCtx = nullptr; ///< SSL_CTX*
  int m_fd = -1;
  std::mutex m_sslMutex; ///< SSL objects are not thread safe: one read or write call at a time (the waits are outside)
  std::atomic<bool> m_closing{false};
  std::atomic<bool> m_tlsError{false};
  mutable std::mutex m_errMutex;
  std::string m_error;
};

} // namespace utilities
} // namespace tvheadend
