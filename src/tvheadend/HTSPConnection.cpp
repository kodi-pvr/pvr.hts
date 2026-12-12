/*
 *  Copyright (C) 2005-2021 Team Kodi (https://kodi.tv)
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSE.md for more information.
 */

#include "HTSPConnection.h"

extern "C"
{
#include "libhts/htsmsg_binary.h"
#include "libhts/sha1.h"
}

#include "IHTSPConnectionListener.h"
#include "InstanceSettings.h"
#include "utilities/Logger.h"
#include "utilities/TCPSocket.h"

#include "kodi/Filesystem.h"
#include "kodi/Network.h"
#include "kodi/addon-instance/PVR.h"
#include "kodi/tools/StringUtils.h"

#include <chrono>
#include <condition_variable>

using namespace tvheadend;
using namespace tvheadend::utilities;

#define FAST_RECONNECT_ATTEMPTS (5)
#define FAST_RECONNECT_INTERVAL (500) // ms
#define SLOW_RECONNECT_INTERVAL (5000) // ms

// Server must support at least this HTSP version.
#define HTSP_MIN_SERVER_VERSION (26)

// Client uses HTSP features up to this version. If the respective addon feature requires HTSP
// features introduced after HTSP_MIN_SERVER_VERSION this feature will only be available if the
// actual server HTSP version matches (runtime HTSP version check).
#define HTSP_CLIENT_VERSION (38)

namespace tvheadend
{

/*
 * HTSP Response handler
 */
class HTSPResponse
{
public:
  HTSPResponse() = default;

  ~HTSPResponse()
  {
    if (m_msg)
      htsmsg_destroy(m_msg);

    Set(nullptr); // ensure signal is sent
  }

  htsmsg_t* Get(std::unique_lock<std::recursive_mutex>& lock, uint32_t timeout)
  {
    m_cond.wait_for(lock, std::chrono::milliseconds(timeout), [this] { return m_flag == true; });
    htsmsg_t* r = m_msg;
    m_msg = nullptr;
    m_flag = false;
    return r;
  }

  bool Aborted() const { return m_aborted; }

  void Abort()
  {
    if (!m_flag)
    {
      m_aborted = true;
      Set(nullptr);
    }
  }

  void Set(htsmsg_t* msg)
  {
    m_msg = msg;
    m_flag = true;
    m_cond.notify_all();
  }

private:
  std::condition_variable_any m_cond;
  bool m_flag = false;
  bool m_aborted = false;
  htsmsg_t* m_msg = nullptr;
};

} // namespace tvheadend

/*
 * HTSP Connection handler
 */

HTSPConnection::HTSPConnection(const std::shared_ptr<InstanceSettings>& settings,
                               IHTSPConnectionListener& connListener)
  : m_settings(settings),
    m_connListener(connListener),
    m_regThread(new HTSPRegister(this)),
    m_ready(false),
    m_seq(0),
    m_serverName(""),
    m_serverVersion(""),
    m_htspVersion(0),
    m_webRoot(""),
    m_challenge(nullptr),
    m_challengeLen(0),
    m_suspended(false),
    m_state(PVR_CONNECTION_STATE_UNKNOWN)
{
}

HTSPConnection::~HTSPConnection()
{
  Stop();
  StopThread();
  delete m_regThread;
  delete m_socket;
  free(m_challenge);
}

void HTSPConnection::Start()
{
  m_stopProcessing = false;

  // Note: "connecting" must only be set one time, before the very first connection attempt, not on every reconnect.
  SetState(PVR_CONNECTION_STATE_CONNECTING);
  CreateThread();
}

void HTSPConnection::Stop()
{
  m_stopProcessing = true;
  Disconnect();
}

/*
 * Info
 */

namespace
{

bool IsIPv6NumericHost(const std::string& str)
{
  bool ret = !str.empty() && str.find(':') != std::string::npos;
  if (ret)
  {
    struct addrinfo hint = {};
    hint.ai_family = PF_UNSPEC;
    hint.ai_flags = AI_NUMERICHOST;

    struct addrinfo* res = nullptr;

    ret = getaddrinfo(str.c_str(), NULL, &hint, &res) == 0;
    if (ret)
      ret = (res->ai_family == AF_INET6);

    freeaddrinfo(res);
  }
  return ret;
}

} // unnamed namespace

std::string HTSPConnection::BuildWebURL(bool credentials, const char* fmt, va_list va) const
{
  // Generate the authentication string (user:pass@)
  std::string auth;
  if (credentials && !m_settings->GetUsername().empty())
  {
    auth = kodi::network::URLEncode(m_settings->GetUsername());
    if (!m_settings->GetPassword().empty())
      auth += ":" + kodi::network::URLEncode(m_settings->GetPassword());
    auth += "@";
  }

  const char* proto = m_settings->GetUseHTTPS() ? "https" : "http";
  bool isIPv6 = IsIPv6NumericHost(m_settings->GetHostname());
  std::string url = kodi::tools::StringUtils::Format(
      "%s://%s%s%s%s:%d", proto, auth.c_str(), isIPv6 ? "[" : "", m_settings->GetHostname().c_str(),
      isIPv6 ? "]" : "", m_settings->GetPortHTTP());

  std::lock_guard<std::recursive_mutex> lock(m_mutex);
  url += m_webRoot;
  url += kodi::tools::StringUtils::FormatV(fmt, va);

  // Kodi's own HTTP stack fetches these URLs (images, /dvrfile, streams) with its CA bundle.
  // CurlFile has no option for a CA file (only the global cainfo of advancedsettings / its bundled
  // cacert.pem): when verification is switched off, or a trusted PEM is configured for a
  // self-signed server, the peer check of THIS URL is switched off ("|verifypeer=false", per URL,
  // no global effect). The HTSP connection itself is verified against the PEM; for these HTTPS
  // fetches the PEM cannot be applied (the addon cannot route Kodi's image / file / stream fetches
  // through its own TLS client). The setting help says so.
  // A fingerprint learned on first use does NOT switch the check off (only one entered by the user
  // does): a certificate trusted once on HTSP must not make Kodi's HTTPS fetches (credentials in
  // URLs) unverified.
  const std::string manualFp = m_settings->GetTlsManualFingerprint();
  if (m_settings->GetUseHTTPS() &&
      (!m_settings->GetTlsVerify() || !m_settings->GetTlsTrustedPem().empty() || !manualFp.empty()))
  {
    url += "|verifypeer=false";
    if ((m_settings->GetTlsVerify() || !manualFp.empty()) && !m_webTlsWarned.exchange(true))
      Logger::Log(LogLevel::LEVEL_WARNING, "HTTPS fetches of images / recordings / streams by Kodi "
                                           "cannot use the trusted certificate file (Kodi has "
                                           "no CA file option): the server certificate is not "
                                           "verified for them. Use a certificate of a CA known "
                                           "to Kodi (advancedsettings cainfo) to avoid this");
  }
  return url;
}

std::string HTSPConnection::GetWebURL(const char* fmt, ...) const
{
  va_list va;
  va_start(va, fmt);
  std::string url = BuildWebURL(true, fmt, va);
  va_end(va);
  return url;
}

std::string HTSPConnection::GetTicketWebURL(const char* fmt, ...) const
{
  va_list va;
  va_start(va, fmt);
  std::string url = BuildWebURL(false, fmt, va);
  va_end(va);
  return url;
}

bool HTSPConnection::WaitForConnection(std::unique_lock<std::recursive_mutex>& lock)
{
  if (!m_ready)
  {
    Logger::Log(LogLevel::LEVEL_TRACE, "waiting for registration...");
    m_regCond.wait_for(lock, std::chrono::milliseconds(m_settings->GetConnectTimeout()),
                       [this] { return m_ready == true; });
  }
  return m_ready;
}

int HTSPConnection::GetProtocol() const
{
  std::lock_guard<std::recursive_mutex> lock(m_mutex);
  return m_htspVersion;
}

std::string HTSPConnection::GetServerName() const
{
  std::lock_guard<std::recursive_mutex> lock(m_mutex);
  return m_serverName;
}

std::string HTSPConnection::GetServerVersion() const
{
  std::lock_guard<std::recursive_mutex> lock(m_mutex);
  return kodi::tools::StringUtils::Format("%s (HTSP v%d)", m_serverVersion.c_str(), m_htspVersion);
}

std::string HTSPConnection::GetServerString() const
{
  std::lock_guard<std::recursive_mutex> lock(m_mutex);
  return kodi::tools::StringUtils::Format("%s:%d", m_settings->GetHostname().c_str(),
                                          m_settings->GetPortHTSP());
}

bool HTSPConnection::HasCapability(const std::string& capability) const
{
  std::lock_guard<std::recursive_mutex> lock(m_mutex);
  return std::find(m_capabilities.begin(), m_capabilities.end(), capability) !=
         m_capabilities.end();
}

void HTSPConnection::OnSleep()
{
  std::lock_guard<std::recursive_mutex> lock(m_mutex);

  Logger::Log(LogLevel::LEVEL_TRACE, "going to sleep (OnSleep)");

  /* close connection, prevent reconnect while suspending/suspended */
  Disconnect();
  m_suspended = true;
}

void HTSPConnection::OnWake()
{
  std::lock_guard<std::recursive_mutex> lock(m_mutex);

  Logger::Log(LogLevel::LEVEL_TRACE, "waking up (OnWake)");

  /* recreate connection */
  m_suspended = false;

  m_wakeCond.notify_all();
}

void HTSPConnection::SetState(PVR_CONNECTION_STATE state)
{
  PVR_CONNECTION_STATE prevState(PVR_CONNECTION_STATE_UNKNOWN);
  PVR_CONNECTION_STATE newState(PVR_CONNECTION_STATE_UNKNOWN);

  {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);

    /* No notification if no state change or while suspended. */
    if (m_state != state && !m_suspended)
    {
      prevState = m_state;
      newState = state;
      m_state = newState;

      Logger::Log(LogLevel::LEVEL_DEBUG, "connection state change (%d -> %d)", prevState, newState);
    }
  }

  if (prevState != newState)
  {
    /* Notify connection state change (callback!) */
    const std::string serverString = GetServerString();
    m_connListener.ConnectionStateChange(serverString, newState, "");
  }
}

void HTSPConnection::AbortPendingRequests()
{
  for (const auto& response : m_messages)
    response.second->Abort();
  m_messages.clear();
}

/*
 * Close the connection
 */
void HTSPConnection::Disconnect()
{
  std::lock_guard<std::recursive_mutex> lock(m_mutex);

  /* Close socket */
  if (m_socket)
  {
    m_socket->Shutdown();
    m_socket->Close();
  }

  /* Signal all waiters and erase messages */
  AbortPendingRequests();
}

/*
 * HTSP STARTTLS (tvheadend): hello, and if the server offers encryption ("tlsoptional" /
 * "tlsrequired" in servercapability) startTLS, then the TLS handshake on the same socket. Runs
 * before the receive loop and the registration thread, so the socket is used synchronously. No
 * credentials are sent here.
 *
 * Returns false on failure (error: reason for the log / notification, tlsFailure: it is an
 * encryption problem, not a plain connection problem).
 */
htsmsg_t* HTSPConnection::ReadPlainMessage(int timeoutMs)
{
  uint8_t lb[4];
  if (m_socket->Read(&lb, 4, timeoutMs) != 4)
    return nullptr;
  const size_t len = (static_cast<size_t>(lb[0]) << 24) + (static_cast<size_t>(lb[1]) << 16) +
                     (static_cast<size_t>(lb[2]) << 8) + lb[3];
  if (len == 0 || len > 1024 * 1024)
    return nullptr;
  uint8_t* buf = static_cast<uint8_t*>(malloc(len));
  if (!buf)
    return nullptr;
  size_t cnt = 0;
  while (cnt < len)
  {
    const int64_t r = m_socket->Read(buf + cnt, static_cast<int64_t>(len - cnt), timeoutMs);
    if (r <= 0)
    {
      free(buf);
      return nullptr;
    }
    cnt += static_cast<size_t>(r);
  }
  return htsmsg_binary_deserialize(buf, len, buf); // frees buf
}

bool HTSPConnection::SendPlainMessage(htsmsg_t* msg)
{
  void* buf = nullptr;
  size_t len = 0;
  const int e = htsmsg_binary_serialize(msg, &buf, &len, -1);
  htsmsg_destroy(msg);
  if (e < 0)
    return false;
  const int64_t c = m_socket->Write(buf, static_cast<int64_t>(len));
  free(buf);
  return c == static_cast<int64_t>(len);
}

bool HTSPConnection::NegotiateEncryption(std::string& error, bool& tlsFailure)
{
  const Encryption mode = m_settings->GetEncryption();
  tlsFailure = false;
  if (mode == Encryption::OFF)
    return true;
#ifndef HTS_ENABLE_TLS
  if (mode == Encryption::REQUIRED)
  {
    error = "encryption is required, but this build has no TLS support";
    tlsFailure = true;
    return false;
  }
  Logger::Log(LogLevel::LEVEL_INFO, "this build has no TLS support, continuing unencrypted");
  return true;
#endif

  const int timeout = m_settings->GetResponseTimeout();
  htsmsg_t* msg = htsmsg_create_map();
  htsmsg_add_str(msg, "method", "hello");
  htsmsg_add_str(msg, "clientname", "Kodi Media Center");
  htsmsg_add_u32(msg, "htspversion", HTSP_CLIENT_VERSION);
  if (!SendPlainMessage(msg))
  {
    error = "failed to send hello";
    return false;
  }
  msg = ReadPlainMessage(timeout);
  if (!msg)
  {
    error = "no reply to hello";
    return false;
  }
  bool offered = false;
  if (htsmsg_t* cap = htsmsg_get_list(msg, "servercapability"))
  {
    htsmsg_field_t* f = nullptr;
    HTSMSG_FOREACH(f, cap)
    {
      if (f->hmf_type == HMF_STR &&
          (!strcmp(f->hmf_str, "tlsoptional") || !strcmp(f->hmf_str, "tlsrequired")))
        offered = true;
    }
  }
  htsmsg_destroy(msg);

  if (!offered)
  {
    if (mode == Encryption::REQUIRED)
    {
      error = "encryption is required, but the server does not offer it (tvheadend: enable HTSP "
              "encryption)";
      tlsFailure = true;
      return false;
    }
    Logger::Log(LogLevel::LEVEL_INFO,
                "the server does not offer encryption, continuing unencrypted");
    return true;
  }

  msg = htsmsg_create_map();
  htsmsg_add_str(msg, "method", "startTLS");
  if (!SendPlainMessage(msg))
  {
    error = "failed to send startTLS";
    return false;
  }
  msg = ReadPlainMessage(timeout);
  if (!msg)
  {
    error = "no reply to startTLS";
    return false;
  }
  const char* err = htsmsg_get_str(msg, "error");
  if (err)
  {
    error = std::string("the server refused startTLS: ") + err;
    tlsFailure = true;
    htsmsg_destroy(msg);
    return false;
  }
  htsmsg_destroy(msg);

  if (!m_socket->StartTls(m_settings->GetConnectTimeout()))
  {
    error = m_socket->GetLastError();
    tlsFailure = true;
    return false;
  }
  Logger::Log(LogLevel::LEVEL_INFO,
              "connection encrypted (TLS), server certificate SHA-256 fingerprint %s",
              m_socket->GetPeerFingerprint().c_str());

  // trust on first use ("if offered", no fingerprint / trusted file): pin the certificate that did
  // not verify, later connections then require exactly this certificate
  std::string reason;
  const std::string learned = m_socket->GetLearnedFingerprint(&reason);
  if (!learned.empty())
  {
    if (m_settings->StoreTlsFingerprint(learned))
    {
      Logger::Log(LogLevel::LEVEL_INFO,
                  "server certificate not verified (%s): trusted on first use, fingerprint %s "
                  "stored (compare it with the one in the tvheadend web UI)",
                  reason.c_str(), learned.c_str());
      kodi::QueueFormattedNotification(QUEUE_INFO, kodi::addon::GetLocalizedString(30537).c_str(),
                                       learned.c_str());
    }
    else
    {
      Logger::Log(LogLevel::LEVEL_WARNING,
                  "server certificate not verified (%s): trusted on first use, fingerprint %s "
                  "could not be saved, pinned for this session only",
                  reason.c_str(), learned.c_str());
      kodi::QueueFormattedNotification(
          QUEUE_WARNING, kodi::addon::GetLocalizedString(30538).c_str(), learned.c_str());
    }
  }
  return true;
}

/*
 * Read message from socket
 *
 * Return false if an error occurs and the connection should be terminated
 */
bool HTSPConnection::ReadMessage()
{
  /* Read 4 byte len */
  constexpr int64_t kHeaderSize = 4;
  uint8_t lb[kHeaderSize];
  const int64_t read = m_socket->Read(&lb, kHeaderSize);
  if (read != kHeaderSize)
    return false;

  const size_t len = (static_cast<size_t>(lb[0]) << 24) + (static_cast<size_t>(lb[1]) << 16) +
                     (static_cast<size_t>(lb[2]) << 8) + lb[3];

  /* Real HTSP messages are far smaller (the biggest are fileRead replies, sized by
     Kodi's read buffer). Anything above this means a desynced/corrupt stream. */
  constexpr size_t kMaxPacketSize = 4 * 1024 * 1024;
  if (len == 0 || len > kMaxPacketSize)
  {
    Logger::Log(LogLevel::LEVEL_ERROR, "invalid packet length %zu, dropping connection", len);
    return false;
  }

  /* Read rest of packet */
  uint8_t* buf = static_cast<uint8_t*>(malloc(len));
  if (!buf)
  {
    Logger::Log(LogLevel::LEVEL_ERROR, "failed to allocate %zu bytes for packet", len);
    return false;
  }
  size_t cnt = 0;
  while (cnt < len)
  {
    const int64_t r =
        m_socket->Read(buf + cnt, static_cast<int64_t>(len - cnt), m_settings->GetResponseTimeout());
    if (r <= 0)
    {
      Logger::Log(LogLevel::LEVEL_ERROR, "failed to read packet from socket");
      free(buf);
      return false;
    }
    cnt += static_cast<size_t>(r);
  }

  /* Deserialize */
  htsmsg_t* msg = htsmsg_binary_deserialize(buf, len, buf);
  if (!msg)
  {
    /* Do not free buf here. Already done by htsmsg_binary_deserialize. */
    Logger::Log(LogLevel::LEVEL_ERROR, "failed to decode message");
    return false;
  }

  /* Sequence number - response */
  uint32_t seq = 0;
  if (htsmsg_get_u32(msg, "seq", &seq) == 0)
  {
    Logger::Log(LogLevel::LEVEL_TRACE, "received response [%d]", seq);
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    HTSPResponseList::iterator it = m_messages.find(seq);
    if (it != m_messages.end())
    {
      it->second->Set(msg);
      return true;
    }
  }

  /* Get method */
  const char* method = htsmsg_get_str(msg, "method");
  if (!method)
  {
    Logger::Log(LogLevel::LEVEL_ERROR, "message without a method");
    htsmsg_destroy(msg);
    return true;
  }

  Logger::Log(LogLevel::LEVEL_TRACE, "receive message [%s]", method);

  /* Pass (if return is true, message is finished) */
  if (m_connListener.ProcessMessage(method, msg))
    htsmsg_destroy(msg);
  // TODO: maybe a copy should be made if it needs to be kept?

  return true;
}

/*
 * Send message to server
 */
bool HTSPConnection::SendMessage0(const char* method, htsmsg_t* msg)
{
  uint32_t seq = 0;
  if (!htsmsg_get_u32(msg, "seq", &seq))
  {
    Logger::Log(LogLevel::LEVEL_TRACE, "sending message [%s : %d]", method, seq);
  }
  else
  {
    Logger::Log(LogLevel::LEVEL_TRACE, "sending message [%s]", method);
  }
  htsmsg_add_str(msg, "method", method);

  /* Serialise */
  void* buf = nullptr;
  size_t len = 0;
  int e = htsmsg_binary_serialize(msg, &buf, &len, -1);
  htsmsg_destroy(msg);
  if (e < 0)
    return false;

  /* Send data */
  int64_t c = m_socket->Write(buf, len);
  free(buf);

  if (c != static_cast<int64_t>(len))
  {
    Logger::Log(LogLevel::LEVEL_ERROR, "Command %s failed: failed to write to socket", method);
    if (!m_suspended)
      Disconnect();

    return false;
  }

  return true;
}

/*
 * Send a message and wait for response
 */
htsmsg_t* HTSPConnection::SendAndWait0(std::unique_lock<std::recursive_mutex>& lock,
                                       const char* method,
                                       htsmsg_t* msg,
                                       int iResponseTimeout)
{
  if (iResponseTimeout == -1)
    iResponseTimeout = m_settings->GetResponseTimeout();

  /* Add Sequence number */
  uint32_t seq = ++m_seq;
  htsmsg_add_u32(msg, "seq", seq);

  HTSPResponse resp;
  m_messages[seq] = &resp;

  /* Send Message (bypass TX check) */
  if (!SendMessage0(method, msg))
  {
    m_messages.erase(seq);
    Logger::Log(LogLevel::LEVEL_ERROR, "Command %s failed: failed to transmit", method);
    return nullptr;
  }

  /* Wait for response */
  msg = resp.Get(lock, iResponseTimeout);
  m_messages.erase(seq);
  if (!msg)
  {
    if (resp.Aborted())
    {
      Logger::Log(LogLevel::LEVEL_DEBUG, "Command %s aborted by connection reset", method);
      return nullptr;
    }
    Logger::Log(LogLevel::LEVEL_ERROR, "Command %s failed: No response received", method);
    if (!m_suspended)
      Disconnect();

    return nullptr;
  }

  /* Check result for errors and announce. */
  uint32_t noaccess = 0;
  if (!htsmsg_get_u32(msg, "noaccess", &noaccess) && noaccess)
  {
    // access denied
    Logger::Log(LogLevel::LEVEL_ERROR, "Command %s failed: Access denied", method);
    htsmsg_destroy(msg);
    return nullptr;
  }
  else
  {
    const char* strError = htsmsg_get_str(msg, "error");
    if (strError)
    {
      Logger::Log(LogLevel::LEVEL_ERROR, "Command %s failed: %s", method, strError);
      htsmsg_destroy(msg);
      return nullptr;
    }
  }

  return msg;
}

/*
 * Send and wait for response
 */
htsmsg_t* HTSPConnection::SendAndWait(std::unique_lock<std::recursive_mutex>& lock,
                                      const char* method,
                                      htsmsg_t* msg,
                                      int iResponseTimeout)
{
  if (iResponseTimeout == -1)
    iResponseTimeout = m_settings->GetResponseTimeout();

  if (!WaitForConnection(lock))
    return nullptr;

  return SendAndWait0(lock, method, msg, iResponseTimeout);
}

bool HTSPConnection::SendHello(std::unique_lock<std::recursive_mutex>& lock)
{
  /* Build message */
  htsmsg_t* msg = htsmsg_create_map();
  htsmsg_add_str(msg, "clientname", "Kodi Media Center");
  htsmsg_add_u32(msg, "htspversion", HTSP_CLIENT_VERSION);

  /* Send and Wait */
  msg = SendAndWait0(lock, "hello", msg);
  if (!msg)
    return false;

  /* Process */

  /* Basic Info */
  const char* webroot = htsmsg_get_str(msg, "webroot");
  m_serverName = htsmsg_get_str(msg, "servername");
  m_serverVersion = htsmsg_get_str(msg, "serverversion");
  m_htspVersion = htsmsg_get_u32_or_default(msg, "htspversion", 0);
  m_webRoot = webroot ? webroot : "";
  Logger::Log(LogLevel::LEVEL_DEBUG, "connected to %s / %s (HTSPv%d)", m_serverName.c_str(),
              m_serverVersion.c_str(), m_htspVersion);

  /* Capabilities */
  m_capabilities.clear();
  htsmsg_t* cap = htsmsg_get_list(msg, "servercapability");
  if (cap)
  {
    htsmsg_field_t* f = nullptr;
    HTSMSG_FOREACH(f, cap)
    {
      if (f->hmf_type == HMF_STR)
        m_capabilities.emplace_back(f->hmf_str);
    }
  }

  /* Authentication */
  const void* chal = nullptr;
  size_t chal_len = 0;
  htsmsg_get_bin(msg, "challenge", &chal, &chal_len);
  if (chal && chal_len)
  {
    m_challenge = malloc(chal_len);
    m_challengeLen = static_cast<int>(chal_len);
    std::memcpy(m_challenge, chal, chal_len);
  }

  htsmsg_destroy(msg);
  return true;
}

bool HTSPConnection::SendAuth(std::unique_lock<std::recursive_mutex>& lock,
                              const std::string& user,
                              const std::string& pass)
{
  htsmsg_t* msg = htsmsg_create_map();
  htsmsg_add_str(msg, "username", user.c_str());

  /* Add Password */
  // Note: we MUST send a digest or TVH will not evaluate the
  struct HTSSHA1* sha = static_cast<struct HTSSHA1*>(malloc(hts_sha1_size));
  uint8_t d[20];
  hts_sha1_init(sha);
  hts_sha1_update(sha, reinterpret_cast<const uint8_t*>(pass.c_str()),
                  static_cast<unsigned int>(pass.length()));
  if (m_challenge)
    hts_sha1_update(sha, static_cast<const uint8_t*>(m_challenge), m_challengeLen);
  hts_sha1_final(sha, d);
  htsmsg_add_bin(msg, "digest", d, sizeof(d));
  free(sha);

  /* Send and Wait */
  msg = SendAndWait0(lock, "authenticate", msg);

  if (!msg)
    return 0;

  if (m_htspVersion >= 26)
  {
    /* Log received permissions */
    Logger::Log(LogLevel::LEVEL_INFO, "  Received permissions:");

    uint32_t u32 = 0;
    if (!htsmsg_get_u32(msg, "admin", &u32))
      Logger::Log(LogLevel::LEVEL_INFO, "  administrator              : %i", u32);
    if (!htsmsg_get_u32(msg, "streaming", &u32))
      Logger::Log(LogLevel::LEVEL_INFO, "  HTSP streaming             : %i", u32);
    if (!htsmsg_get_u32(msg, "dvr", &u32))
      Logger::Log(LogLevel::LEVEL_INFO, "  HTSP DVR                   : %i", u32);
    if (!htsmsg_get_u32(msg, "faileddvr", &u32))
      Logger::Log(LogLevel::LEVEL_INFO, "  Failed/aborted DVR         : %i", u32);
    if (!htsmsg_get_u32(msg, "anonymous", &u32))
      Logger::Log(LogLevel::LEVEL_INFO, "  anonymous HTSP only        : %i", u32);
    if (!htsmsg_get_u32(msg, "limitall", &u32))
      Logger::Log(LogLevel::LEVEL_INFO, "  global connection limit    : %i", u32);
    if (!htsmsg_get_u32(msg, "limitdvr", &u32))
      Logger::Log(LogLevel::LEVEL_INFO, "  DVR connection limit       : %i", u32);
    if (!htsmsg_get_u32(msg, "limitstreaming", &u32))
      Logger::Log(LogLevel::LEVEL_INFO, "  streaming connection limit : %i", u32);
  }

  htsmsg_destroy(msg);
  return 1;
}

/**
 * Register the connection, hello+auth
 */
void HTSPConnection::Register()
{
  std::string user = m_settings->GetUsername();
  std::string pass = m_settings->GetPassword();

  {
    std::unique_lock<std::recursive_mutex> lock(m_mutex);

    /* Send Greeting */
    Logger::Log(LogLevel::LEVEL_DEBUG, "sending hello");
    if (!SendHello(lock))
    {
      Logger::Log(LogLevel::LEVEL_ERROR, "failed to send hello");
      SetState(PVR_CONNECTION_STATE_SERVER_MISMATCH);
      goto fail;
    }

    /* Check htsp server version against client minimum htsp version */
    if (m_htspVersion < HTSP_MIN_SERVER_VERSION)
    {
      Logger::Log(
          LogLevel::LEVEL_ERROR,
          "server htsp version (v%d) does not match minimum htsp version required by client (v%d)",
          m_htspVersion, HTSP_MIN_SERVER_VERSION);
      SetState(PVR_CONNECTION_STATE_VERSION_MISMATCH);
      goto fail;
    }

    /* Send Auth */
    Logger::Log(LogLevel::LEVEL_DEBUG, "sending auth");
    if (!SendAuth(lock, user, pass))
    {
      SetState(PVR_CONNECTION_STATE_ACCESS_DENIED);
      goto fail;
    }

    /* Rebuild state */
    Logger::Log(LogLevel::LEVEL_DEBUG, "rebuilding state");
    if (!m_connListener.Connected(lock))
      goto fail;

    Logger::Log(LogLevel::LEVEL_DEBUG, "registered");
    SetState(PVR_CONNECTION_STATE_CONNECTED);

    m_ready = true;
    m_regCond.notify_all();
    return;
  }

fail:
  if (!m_suspended)
  {
    /* Don't immediately reconnect (spare server CPU cycles) */
    Sleep(SLOW_RECONNECT_INTERVAL);
    Disconnect();
  }
}

/*
 * Main thread loop for connection and rx handling
 */
void HTSPConnection::Process()
{
  bool log = false;
  unsigned int retryAttempt = 0;

  while (!ShouldStopProcessing())
  {
    Logger::Log(LogLevel::LEVEL_DEBUG, "new connection requested");

    std::string host = m_settings->GetHostname();
    int port = m_settings->GetPortHTSP();
    int timeout = m_settings->GetConnectTimeout();

    /* Create socket (ensure mutex protection) */
    {
      std::lock_guard<std::recursive_mutex> lock(m_mutex);
      AbortPendingRequests();
      if (m_socket)
        delete m_socket;

      m_connListener.Disconnected();
      TlsConfig tls;
      tls.fingerprint = m_settings->GetTlsFingerprint();
      tls.verify = m_settings->GetTlsVerify();
      tls.trustedPem = m_settings->GetTlsTrustedPem();
      tls.caBundle = kodi::vfs::TranslateSpecialProtocol("special://xbmc/system/certs/cacert.pem");
      tls.trustOnFirstUse = m_settings->GetEncryption() == Encryption::IF_OFFERED;
      m_socket = new TCPSocket(host, port, tls);
      m_ready = false;
      if (m_challenge)
      {
        free(m_challenge);
        m_challenge = nullptr;
      }
    }

    {
      std::unique_lock<std::recursive_mutex> lock(m_mutex);
      while (m_suspended && !ShouldStopProcessing())
      {
        m_wakeCond.wait_for(lock, std::chrono::milliseconds(1000));
      }
    }

    if (ShouldStopProcessing())
      break;

    if (!log)
    {
      Logger::Log(LogLevel::LEVEL_DEBUG, "connecting to %s:%d%s", host.c_str(), port,
                  m_settings->GetEncryption() == Encryption::OFF
                      ? ""
                      : (m_settings->GetEncryption() == Encryption::REQUIRED
                             ? " (encryption required)"
                             : " (encryption if offered)"));
      log = true;
    }
    else
    {
      Logger::Log(LogLevel::LEVEL_TRACE, "connecting to %s:%d", host.c_str(), port);
    }

    /* wakeup server */
    std::string wol_mac = m_settings->GetWolMac();
    if (!wol_mac.empty())
    {
      Logger::Log(LogLevel::LEVEL_TRACE, "send wol packet...");
      if (!kodi::network::WakeOnLan(wol_mac))
      {
        Logger::Log(LogLevel::LEVEL_ERROR, "Error waking up Server at MAC-Address %s",
                    wol_mac.c_str());
      }
    }

    /* Connect */
    Logger::Log(LogLevel::LEVEL_TRACE, "waiting for connection...");
    std::string failReason;
    bool tlsFailure = false;
    bool opened = m_socket->Open(timeout);
    if (opened && !NegotiateEncryption(failReason, tlsFailure))
    {
      m_socket->Shutdown();
      m_socket->Close();
      opened = false;
      if (!tlsFailure)
        Logger::Log(LogLevel::LEVEL_ERROR, "HTSP handshake with %s:%d failed: %s", host.c_str(),
                    port, failReason.c_str());
    }
    if (!opened)
    {
      /* Unable to connect */
      if (tlsFailure)
      {
        Logger::Log(LogLevel::LEVEL_ERROR, "encrypted connection to %s:%d failed: %s", host.c_str(),
                    port, failReason.c_str());
        if (failReason != m_lastTlsError) // one notification per distinct reason, not one per retry
        {
          m_lastTlsError = failReason;
          kodi::QueueFormattedNotification(
              QUEUE_ERROR, kodi::addon::GetLocalizedString(30529).c_str(), failReason.c_str());
        }
      }
      else if (failReason.empty())
        Logger::Log(LogLevel::LEVEL_ERROR, "unable to connect to %s:%d", host.c_str(), port);
      SetState(PVR_CONNECTION_STATE_SERVER_UNREACHABLE);

      // Retry a few times with a short interval, after that with the default timeout
      if (++retryAttempt <= FAST_RECONNECT_ATTEMPTS)
        Sleep(FAST_RECONNECT_INTERVAL);
      else
        Sleep(timeout);

      continue;
    }

    Logger::Log(LogLevel::LEVEL_DEBUG, "connected");
    m_lastTlsError.clear();
    log = false;
    retryAttempt = 0;

    /* Start connect thread */
    m_regThread->CreateThread();

    /* Receive loop */
    while (!ShouldStopProcessing())
    {
      if (!ReadMessage())
        break;
    }

    /* Stop connect thread (if not already) */
    m_regThread->StopThread();
  }
}
