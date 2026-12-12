/*
 *  Copyright (C) 2005-2021 Team Kodi (https://kodi.tv)
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSE.md for more information.
 */

#include "TCPSocket.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>

#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <arpa/inet.h>

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509_vfy.h>
#include <openssl/x509v3.h>

namespace
{

bool IsIpLiteral(const std::string& h)
{
  unsigned char buf[16];
  return inet_pton(AF_INET, h.c_str(), buf) == 1 || inet_pton(AF_INET6, h.c_str(), buf) == 1;
}

size_t LoadCaFile(X509_STORE* st, const std::string& f)
{
  if (f.empty())
    return 0;
  const size_t before = sk_X509_OBJECT_num(X509_STORE_get0_objects(st));
  X509_STORE_load_file(st, f.c_str());
  ERR_clear_error();
  return sk_X509_OBJECT_num(X509_STORE_get0_objects(st)) - before;
}

size_t LoadCaDir(X509_STORE* st, const std::string& dir)
{
  DIR* d = opendir(dir.c_str());
  if (!d)
    return 0;
  size_t n = 0;
  while (struct dirent* e = readdir(d))
  {
    if (e->d_name[0] == '.')
      continue;
    const std::string f = dir + "/" + e->d_name;
    struct stat sb;
    if (stat(f.c_str(), &sb) != 0 || !S_ISREG(sb.st_mode))
      continue;
    n += LoadCaFile(st, f);
  }
  closedir(d);
  return n;
}

uint64_t MillisecondsSinceEpoch()
{
  const auto duration = std::chrono::system_clock::now().time_since_epoch();
  return std::chrono::duration_cast<std::chrono::milliseconds>(duration).count();
}

} // unnamed namespace

using namespace tvheadend::utilities;

TCPSocket::TCPSocket(const std::string& host, uint16_t port, const TlsConfig& tls)
  : m_endpoint(host, port), m_host(host), m_tlsCfg(tls)
{
}

std::string TCPSocket::GetLastError() const
{
  std::lock_guard<std::mutex> lock(m_errMutex);
  return m_error;
}

TCPSocket::~TCPSocket()
{
  Close();
  TlsFree();
}

bool TCPSocket::Open(uint64_t iTimeoutMs /*= 0*/)
{
  // a stale TLS failure of an earlier attempt must not be reported for this one (server down: "unable to connect")
  m_tlsError = false;
  {
    std::lock_guard<std::mutex> lock(m_errMutex);
    m_error.clear();
  }
  try
  {
    auto socket = GetSocket(true);

    int status = socket->connect(iTimeoutMs).value; // connect non-blocking

    if (status == kissnet::socket_status::valid)
      socket->set_tcp_no_delay(true);
    else
      return false;

    if (m_tlsCfg.enabled)
    {
      m_closing = false;
      m_tlsError = false;
      {
        std::lock_guard<std::mutex> lock(m_errMutex);
        m_error.clear();
      }
      const int fd = static_cast<int>(socket->get_native_socket());
      fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
      if (!TlsHandshake(fd, iTimeoutMs))
      {
        m_tlsError = true;
        TlsFree();
        socket->close();
        ResetSocket();
        return false;
      }
    }
    return true;
  }
  catch (std::runtime_error const&)
  {
    ResetSocket();
    return false;
  }
}

void TCPSocket::Shutdown()
{
  auto socket = GetSocket();
  if (!socket)
    return;

  m_closing = true;
  try
  {
    socket->shutdown();
  }
  catch (std::runtime_error const&)
  {
  }
}

void TCPSocket::Close()
{
  auto socket = GetSocket();
  if (!socket)
    return;

  m_closing = true;
  try
  {
    TlsFree();
    socket->close();
    ResetSocket();
  }
  catch (std::runtime_error const&)
  {
  }
}

int64_t TCPSocket::Read(void* data, int64_t len, uint64_t iTimeoutMs /*= 0*/)
{
  auto socket = GetSocket();
  if (!socket)
    return -1;

  if (m_tlsCfg.enabled)
    return TlsRead(data, len, iTimeoutMs);

  try
  {
    bool bError = false;
    uint64_t iNow = 0;
    uint64_t iTarget = 0;
    int64_t iBytesRead = 0;

    if (iTimeoutMs > 0)
    {
      iNow = MillisecondsSinceEpoch();
      iTarget = iNow + iTimeoutMs;
    }

    while (!bError && iBytesRead >= 0 && iBytesRead < static_cast<int64_t>(len) &&
           (iTimeoutMs == 0 || iTarget > iNow))
    {
      if (iTimeoutMs > 0)
      {
        const kissnet::socket_status status = socket->select(kissnet::fds_read, iTimeoutMs);

        if (status.value == kissnet::socket_status::timed_out ||
            status.value == kissnet::socket_status::errored)
        {
          bError = true;
        }
      }

      const auto [iReadResult, status] =
          (iTimeoutMs > 0) ? socket->recv(static_cast<std::byte*>(data) + iBytesRead,
                                          static_cast<size_t>(len - iBytesRead), false /* no wait */)
                           : socket->recv(static_cast<std::byte*>(data), static_cast<size_t>(len),
                                          true /* wait */);

      if (iTimeoutMs > 0)
        iNow = MillisecondsSinceEpoch();

      if (iReadResult < 0)
      {
        if (iTimeoutMs > 0 &&
            status.value == kissnet::socket_status::non_blocking_would_have_blocked)
          continue; // again

        return (iBytesRead > 0) ? iBytesRead : -1;
      }
      else if (iReadResult == 0 || (iReadResult != static_cast<int64_t>(len) && iTimeoutMs == 0))
      {
        bError = true;
      }

      iBytesRead += iReadResult;
    }

    return iBytesRead;
  }
  catch (std::runtime_error const&)
  {
    return -1;
  }
}

int64_t TCPSocket::Write(void* data, int64_t len)
{
  auto socket = GetSocket();
  if (!socket)
    return -1;

  if (m_tlsCfg.enabled)
    return TlsWrite(data, len);

  try
  {
    const auto [data_size, status] = socket->send(static_cast<std::byte*>(data),
                                                  static_cast<size_t>(len));
    return data_size;
  }
  catch (std::runtime_error const&)
  {
    return -1;
  }
}

std::shared_ptr<kissnet::tcp_socket> TCPSocket::GetSocket(bool bCreate /*= false*/)
{
  std::lock_guard<std::recursive_mutex> lock(m_mutex);

  if (bCreate && !m_socket)
    m_socket.reset(new kissnet::tcp_socket(m_endpoint));

  return m_socket;
}

void TCPSocket::ResetSocket()
{
  std::lock_guard<std::recursive_mutex> lock(m_mutex);
  m_socket.reset();
}

// ------------------------------------------------------------------ TLS (OpenSSL on the connected kissnet socket)

bool TCPSocket::WaitFd(int fd, short events, int timeoutMs)
{
  struct pollfd pf;
  pf.fd = fd;
  pf.events = events;
  pf.revents = 0;
  return poll(&pf, 1, timeoutMs) > 0;
}

void TCPSocket::TlsFree()
{
  std::lock_guard<std::mutex> lock(m_sslMutex);
  if (m_ssl)
  {
    SSL_set_quiet_shutdown(static_cast<SSL*>(m_ssl), 1);
    SSL_free(static_cast<SSL*>(m_ssl));
    m_ssl = nullptr;
  }
  if (m_sslCtx)
  {
    SSL_CTX_free(static_cast<SSL_CTX*>(m_sslCtx));
    m_sslCtx = nullptr;
  }
}

bool TCPSocket::TlsHandshake(int fd, uint64_t iTimeoutMs)
{
  auto fail = [this](const std::string& msg)
  {
    std::lock_guard<std::mutex> lock(m_errMutex);
    m_error = msg;
    ERR_clear_error();
  };

  SSL_CTX* ctx = SSL_CTX_new(TLS_client_method());
  if (!ctx)
  {
    fail("TLS initialisation failed");
    return false;
  }
  SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
  SSL_CTX_set_mode(ctx, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);

  std::string caInfo;
  if (m_tlsCfg.verify)
  {
    X509_STORE* st = SSL_CTX_get_cert_store(ctx);
    size_t n = 0;
    if (!m_tlsCfg.trustedPem.empty())
    {
      n = LoadCaFile(st, m_tlsCfg.trustedPem);
      caInfo = m_tlsCfg.trustedPem;
      if (!n)
      {
        SSL_CTX_free(ctx);
        fail("cannot read a certificate from the trusted certificate file " + m_tlsCfg.trustedPem);
        return false;
      }
      // the server certificate itself (self-signed or not) is a trust anchor
      X509_STORE_set_flags(st, X509_V_FLAG_PARTIAL_CHAIN);
    }
    else
    {
      const char* ef = getenv("SSL_CERT_FILE");
      const char* ed = getenv("SSL_CERT_DIR");
      if (ef && *ef)
      {
        n += LoadCaFile(st, ef);
        caInfo = ef;
      }
      if (ed && *ed)
      {
        n += LoadCaDir(st, ed);
        caInfo += (caInfo.empty() ? "" : ", ") + std::string(ed);
      }
      if (!n && (n = LoadCaFile(st, m_tlsCfg.caBundle)) > 0)
        caInfo = m_tlsCfg.caBundle;
      if (!n)
        for (const char* f : {"/etc/ssl/certs/ca-certificates.crt", "/etc/pki/tls/certs/ca-bundle.crt", "/etc/ssl/cert.pem"})
          if ((n = LoadCaFile(st, f)) > 0)
          {
            caInfo = f;
            break;
          }
      if (!n && (n = LoadCaDir(st, "/etc/ssl/certs")) > 0)
        caInfo = "/etc/ssl/certs";
      if (!n)
      {
        SSL_CTX_free(ctx);
        fail("no CA certificates found to verify the server certificate (set a trusted certificate file)");
        return false;
      }
    }
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, nullptr);
  }
  else
    SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, nullptr);

  SSL* ssl = SSL_new(ctx);
  if (!ssl)
  {
    SSL_CTX_free(ctx);
    fail("TLS initialisation failed");
    return false;
  }
  SSL_set_fd(ssl, fd);
  const bool ip = IsIpLiteral(m_host);
  if (!ip)
    SSL_set_tlsext_host_name(ssl, m_host.c_str()); // SNI (not for IP literals, RFC 6066)
  if (m_tlsCfg.verify)
  {
    if (ip)
      X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(ssl), m_host.c_str());
    else
      SSL_set1_host(ssl, m_host.c_str());
  }
  SSL_set_connect_state(ssl);

  const auto t0 = std::chrono::steady_clock::now();
  const auto limit = std::chrono::milliseconds(iTimeoutMs > 0 ? iTimeoutMs : 10000);
  for (;;)
  {
    const int r = SSL_connect(ssl);
    if (r == 1)
      break;
    const int e = SSL_get_error(ssl, r);
    const auto left = limit - std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0);
    if (!m_closing && left.count() > 0 && (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE))
    {
      WaitFd(fd, e == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT, static_cast<int>(std::min<int64_t>(left.count(), 200)));
      continue;
    }
    std::string msg = "TLS handshake with " + m_host + " failed";
    const long vr = SSL_get_verify_result(ssl);
    if (vr != X509_V_OK)
    {
      msg += std::string(": certificate not trusted (") + X509_verify_cert_error_string(vr) + ")";
      if (vr == X509_V_ERR_HOSTNAME_MISMATCH || vr == X509_V_ERR_IP_ADDRESS_MISMATCH)
        msg += ", the certificate does not match the server name " + m_host;
    }
    else if (e == SSL_ERROR_SYSCALL || e == SSL_ERROR_ZERO_RETURN)
      msg += ": the server closed the connection (is this a TLS port?)";
    else if (left.count() <= 0)
      msg += ": timeout";
    else
    {
      const unsigned long ee = ERR_peek_last_error();
      if (ee)
      {
        char b[256];
        ERR_error_string_n(ee, b, sizeof(b));
        msg += std::string(": ") + b;
      }
    }
    SSL_free(ssl);
    SSL_CTX_free(ctx);
    fail(msg);
    return false;
  }

  {
    std::lock_guard<std::mutex> lock(m_sslMutex);
    m_ssl = ssl;
    m_sslCtx = ctx;
    m_fd = fd;
  }
  return true;
}

int64_t TCPSocket::TlsRead(void* data, int64_t len, uint64_t iTimeoutMs)
{
  const auto t0 = std::chrono::steady_clock::now();
  int64_t got = 0;
  while (got < len)
  {
    int e = SSL_ERROR_NONE;
    int r = 0;
    int fd;
    {
      std::lock_guard<std::mutex> lock(m_sslMutex);
      if (!m_ssl)
        return got > 0 ? got : -1;
      fd = m_fd;
      SSL* ssl = static_cast<SSL*>(m_ssl);
      r = SSL_read(ssl, static_cast<char*>(data) + got, static_cast<int>(std::min<int64_t>(len - got, 1 << 20)));
      if (r <= 0)
      {
        e = SSL_get_error(ssl, r);
        ERR_clear_error();
      }
    }
    if (r > 0)
    {
      got += r;
      continue;
    }
    if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE)
    {
      if (m_closing)
        return got > 0 ? got : -1;
      int slice = 100;
      if (iTimeoutMs > 0)
      {
        const auto el = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        if (static_cast<uint64_t>(el) >= iTimeoutMs)
          return got; // timeout (like the plain socket: what has been read so far)
        slice = static_cast<int>(std::min<int64_t>(slice, static_cast<int64_t>(iTimeoutMs) - el));
      }
      WaitFd(fd, e == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT, slice);
      continue;
    }
    return got > 0 ? got : -1; // closed (SSL_ERROR_ZERO_RETURN / SYSCALL) or a TLS error
  }
  return got;
}

int64_t TCPSocket::TlsWrite(const void* data, int64_t len)
{
  int64_t sent = 0;
  while (sent < len)
  {
    int e = SSL_ERROR_NONE;
    int r = 0;
    int fd;
    {
      std::lock_guard<std::mutex> lock(m_sslMutex);
      if (!m_ssl)
        return -1;
      fd = m_fd;
      SSL* ssl = static_cast<SSL*>(m_ssl);
      r = SSL_write(ssl, static_cast<const char*>(data) + sent, static_cast<int>(std::min<int64_t>(len - sent, 1 << 20)));
      if (r <= 0)
      {
        e = SSL_get_error(ssl, r);
        ERR_clear_error();
      }
    }
    if (r > 0)
    {
      sent += r;
      continue;
    }
    if ((e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) && !m_closing)
    {
      WaitFd(fd, e == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT, 100);
      continue;
    }
    return -1;
  }
  return sent;
}
