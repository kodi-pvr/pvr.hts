/*
 *  Copyright (C) 2005-2021 Team Kodi (https://kodi.tv)
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSE.md for more information.
 */

#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdarg>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

extern "C"
{
#include "libhts/htsmsg.h"
}

#include "kodi/addon-instance/pvr/General.h"
#include "kodi/tools/Thread.h"

namespace tvheadend
{

class HTSPRegister;
class HTSPResponse;
class IHTSPConnectionListener;
class InstanceSettings;

namespace utilities
{
class TCPSocket;
}

typedef std::map<uint32_t, HTSPResponse*> HTSPResponseList;

/*
 * HTSP Connection
 */
class HTSPConnection : public kodi::tools::CThread
{
public:
  HTSPConnection(const std::shared_ptr<InstanceSettings>& settings,
                 IHTSPConnectionListener& connListener);
  ~HTSPConnection() override;

  void Start();
  void Stop();
  void Disconnect();

  bool SendMessage0(const char* method, htsmsg_t* m);
  htsmsg_t* SendAndWait0(std::unique_lock<std::recursive_mutex>& lock,
                         const char* method,
                         htsmsg_t* m,
                         int iResponseTimeout = -1);
  htsmsg_t* SendAndWait(std::unique_lock<std::recursive_mutex>& lock,
                        const char* method,
                        htsmsg_t* m,
                        int iResponseTimeout = -1);

  int GetProtocol() const;
  /// the HTSP session is registered (false while the connection is down / reconnecting)
  bool IsReady() const
  {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    return m_ready;
  }

  /// URL of the server's HTTP side with the user:pass@ credentials (images; no ticket exists for
  /// them)
  std::string GetWebURL(const char* fmt, ...) const;
  /// the same without credentials: for paths which carry a ticket (?ticket=, HTSP getTicket)
  std::string GetTicketWebURL(const char* fmt, ...) const;
  std::string GetWebRoot() const { return m_webRoot; }

  std::string GetServerName() const;
  std::string GetServerVersion() const;
  std::string GetServerString() const;

  bool HasCapability(const std::string& capability) const;

  std::recursive_mutex& Mutex() { return m_mutex; }

  void OnSleep();
  void OnWake();

private:
  // CThread iplementation
  void Process() override;

  bool ShouldStopProcessing() const { return m_stopProcessing || m_threadStop; }

  void Register();
  void AbortPendingRequests();
  bool ReadMessage();
  bool NegotiateEncryption(std::string& error, bool& tlsFailure);
  htsmsg_t* ReadPlainMessage(int timeoutMs);
  bool SendPlainMessage(htsmsg_t* msg);
  bool SendHello(std::unique_lock<std::recursive_mutex>& lock);
  bool SendAuth(std::unique_lock<std::recursive_mutex>& lock,
                const std::string& u,
                const std::string& p);

  void SetState(PVR_CONNECTION_STATE state);
  bool WaitForConnection(std::unique_lock<std::recursive_mutex>& lock);

  /*
   * HTSP Connection registration thread
   */
  class HTSPRegister : public kodi::tools::CThread
  {
  public:
    HTSPRegister(HTSPConnection* conn) : m_conn(conn) {}

    ~HTSPRegister() override { StopThread(); }

  private:
    // CThread implementation
    void Process() override { m_conn->Register(); }

    HTSPConnection* m_conn;
  };

  std::shared_ptr<InstanceSettings> m_settings;
  IHTSPConnectionListener& m_connListener;
  tvheadend::utilities::TCPSocket* m_socket = nullptr;
  mutable std::recursive_mutex m_mutex;
  HTSPRegister* m_regThread;
  std::condition_variable_any m_regCond;
  std::condition_variable_any m_wakeCond;
  bool m_ready;
  uint32_t m_seq;
  std::string m_serverName;
  std::string m_serverVersion;
  int m_htspVersion;
  std::string m_webRoot;
  std::string BuildWebURL(bool credentials, const char* fmt, va_list va) const;
  mutable std::atomic<bool> m_webTlsWarned{false};
  void* m_challenge;
  int m_challengeLen;

  HTSPResponseList m_messages;
  std::vector<std::string> m_capabilities;

  bool m_suspended;
  PVR_CONNECTION_STATE m_state;

  std::atomic<bool> m_stopProcessing = false;
  std::string m_lastTlsError; ///< last TLS failure reason notified (Process thread only)
};

} // namespace tvheadend
