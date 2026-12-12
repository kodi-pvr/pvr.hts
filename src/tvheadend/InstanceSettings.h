/*
 *  Copyright (C) 2005-2021 Team Kodi (https://kodi.tv)
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSE.md for more information.
 */

#pragma once

#include "kodi/AddonBase.h"

#include <mutex>
#include <string>

namespace tvheadend
{
/**
   * Represents the current addon instance settings
   */
/// HTSP encryption (STARTTLS, tvheadend#2408)
enum class Encryption
{
  OFF = 0, ///< never start TLS
  IF_OFFERED = 1, ///< start TLS if the server offers it (default)
  REQUIRED = 2 ///< fail if the server does not offer it
};

class InstanceSettings
{
public:
  explicit InstanceSettings(kodi::addon::IAddonInstance& instance);

  /**
   * Set a value according to key definition in instance-settings.xml
   */
  ADDON_STATUS SetSetting(const std::string& key, const kodi::addon::CSettingValue& value);

  /**
   * Getters for the settings values
   */
  std::string GetHostname() const { return m_strHostname; }
  const char* GetConstCharHostname() const { return m_strHostname.c_str(); }
  int GetPortHTSP() const { return m_iPortHTSP; }
  /// HTTPS on: the HTTPS port (tvheadend's own HTTPS listener); else the plain HTTP port
  int GetPortHTTP() const { return m_bUseHTTPS ? m_iPortHTTPS : m_iPortHTTP; }
  /// https:// for all HTTP URLs (WHEP, tickets, recordings, images)
  bool GetUseHTTPS() const { return m_bUseHTTPS; }
  /// HTSP encryption (STARTTLS)
  Encryption GetEncryption() const { return m_encryption; }
  bool GetTlsVerify() const { return m_bTlsVerify; }
  /// PEM file of the trusted (self-signed / private CA) server certificate, empty: Kodi's CA bundle
  std::string GetTlsTrustedPem() const { return m_strTlsTrustedPem; }
  /// SHA-256 fingerprint of the HTSP server certificate to pin (empty: verify the certificate)
  std::string GetTlsFingerprint() const
  {
    std::lock_guard<std::mutex> lock(m_tlsFpMutex);
    return m_strTlsFingerprint;
  }
  /// The fingerprint was entered by the user (not learned on first use): only then are Kodi's HTTPS
  /// fetches not verified
  std::string GetTlsManualFingerprint() const;
  /// Trust on first use: pin the fingerprint of the server certificate (in memory and in the
  /// instance settings).
  /// @return true if it was saved, false if it is pinned for this session only
  bool StoreTlsFingerprint(const std::string& fingerprint);
  std::string GetUsername() const { return m_strUsername; }
  std::string GetPassword() const { return m_strPassword; }
  std::string GetWolMac() const { return m_strWolMac; }
  int GetConnectTimeout() const { return m_iConnectTimeout; }
  int GetResponseTimeout() const { return m_iResponseTimeout; }
  bool GetAsyncEpg() const { return m_bAsyncEpg; }
  int GetTotalTuners() const { return m_iTotalTuners; }
  int GetPreTunerCloseDelay() const { return m_iPreTunerCloseDelay; }
  bool GetAutorecUseRegEx() const { return m_bAutorecUseRegEx; }
  std::string GetStreamingProfile() const { return m_strStreamingProfile; }
  bool GetStreamingHTTP() const { return m_bUseHTTPStreaming; }
  int GetStreamingTransport() const { return m_iStreamingTransport; } // 0 = HTSP, 1 = WHEP
  bool GetPretunerEnabled() const { return m_bPretunerEnabled; }
  bool WhepBandwidthAdaptation() const { return m_bWhepBandwidthAdaptation; }
  bool WhepOfferH265() const { return m_bWhepOfferH265; }
  bool WhepAudioTracks() const { return m_bWhepAudioTracks; }
  std::string WhepAudioLang() const { return m_strWhepAudioLang; }
#ifdef HTS_ENABLE_WHEP
  bool UseWHEP() const { return m_iStreamingTransport == 1; }
#else
  bool UseWHEP() const { return false; } // built without WebRTC (ENABLE_WHEP=OFF): always HTSP
#endif
  int GetDvrPriority() const { return m_iDvrPriority; }
  int GetDvrDupdetect() const { return m_iDvrDupdetect; }
  int GetDvrLifetime(bool asEnum = false) const;
  bool GetDvrPlayStatus() const { return m_bDvrPlayStatus; }
  int GetStreamReadChunkSize() const { return m_iStreamReadChunkSizeKB; }
  bool GetIgnoreDuplicateSchedules() const { return m_bIgnoreDuplicateSchedules; }
  bool GetDvrUseBackendFolderCreation() const { return m_bDvrUseBackendFolderCreation; }
  int GetStreamStalledThreshold() const { return m_streamStalledThreshold; }

private:
  InstanceSettings(const InstanceSettings&) = delete;
  void operator=(const InstanceSettings&) = delete;

  /**
   * Read all settings defined in instance-settings.xml
   */
  void ReadSettings();

  /**
   * Setters
   */
  void SetHostname(const std::string& value) { m_strHostname = value; }
  void SetPortHTSP(int value) { m_iPortHTSP = value; }
  void SetPortHTTP(int value) { m_iPortHTTP = value; }
  void SetUseHTTPS(bool value) { m_bUseHTTPS = value; }
  void SetUsername(const std::string& value) { m_strUsername = value; }
  void SetPassword(const std::string& value) { m_strPassword = value; }
  void SetWolMac(const std::string& value) { m_strWolMac = value; }
  void SetConnectTimeout(int value) { m_iConnectTimeout = value; }
  void SetResponseTimeout(int value) { m_iResponseTimeout = value; }
  void SetAsyncEpg(bool value) { m_bAsyncEpg = value; }
  void SetTotalTuners(int value) { m_iTotalTuners = value; }
  void SetPreTunerCloseDelay(int value) { m_iPreTunerCloseDelay = value; }
  void SetAutorecUseRegEx(bool value) { m_bAutorecUseRegEx = value; }
  void SetStreamingProfile(const std::string& value) { m_strStreamingProfile = value; }
  void SetStreamingHTTP(bool value) { m_bUseHTTPStreaming = value; }
  void SetStreamingTransport(int value) { m_iStreamingTransport = value; }
  void SetDvrPriority(int value) { m_iDvrPriority = value; }
  void SetDvrLifetime(int value) { m_iDvrLifetime = value; }
  void SetDvrDupdetect(int value) { m_iDvrDupdetect = value; }
  void SetDvrPlayStatus(bool value) { m_bDvrPlayStatus = value; }
  void SetStreamReadChunkSizeKB(int value) { m_iStreamReadChunkSizeKB = value; }
  void SetIgnoreDuplicateSchedules(bool value) { m_bIgnoreDuplicateSchedules = value; }
  void SetDvrUseBackendFolderCreation(bool value) { m_bDvrUseBackendFolderCreation = value; }
  void SetStreamStalledThreshold(int value) { m_streamStalledThreshold = value; }

  /**
   * Read/Set values according to definition in settings.xml
   */
  std::string ReadStringSetting(const std::string& key, const std::string& def) const;
  void MigrateSettings();
  int ReadIntSetting(const std::string& key, int def) const;
  bool ReadBoolSetting(const std::string& key, bool def) const;

  // @return ADDON_STATUS_OK if value has not changed, ADDON_STATUS_NEED_RESTART otherwise
  ADDON_STATUS SetStringSetting(const std::string& oldValue,
                                const kodi::addon::CSettingValue& newValue);
  ADDON_STATUS SetIntSetting(int oldValue, const kodi::addon::CSettingValue& newValue);
  ADDON_STATUS SetBoolSetting(bool oldValue, const kodi::addon::CSettingValue& newValue);

  kodi::addon::IAddonInstance& m_instance;

  std::string m_strHostname;
  int m_iPortHTSP;
  int m_iPortHTTP;
  bool m_bUseHTTPS;
  Encryption m_encryption = Encryption::IF_OFFERED;
  std::string m_strTlsFingerprint; ///< guarded by m_tlsFpMutex (trust on first use)
  /// fingerprint learned on first use (hidden setting); m_strTlsFingerprint differs from it:
  /// entered by the user
  std::string m_strTlsFingerprintLearned; ///< guarded by m_tlsFpMutex
  mutable std::mutex m_tlsFpMutex;
  int m_iPortHTTPS = 9443;
  bool m_bTlsVerify = true;
  std::string m_strTlsTrustedPem;
  std::string m_strUsername;
  std::string m_strPassword;
  std::string m_strWolMac;
  int m_iConnectTimeout;
  int m_iResponseTimeout;
  bool m_bAsyncEpg;
  bool m_bPretunerEnabled;
  int m_iTotalTuners;
  int m_iPreTunerCloseDelay;
  bool m_bAutorecUseRegEx;
  std::string m_strStreamingProfile;
  bool m_bUseHTTPStreaming;
  int m_iStreamingTransport = 0;
  /// offer H.265 besides H.264 (the server then passes HEVC channels through)
  bool m_bWhepOfferH265 = true;
  /// false: no transport-cc / REMB feedback (server never adapts the bitrate)
  bool m_bWhepBandwidthAdaptation = true;
  bool m_bWhepAudioTracks = true; ///< true: all audio tracks (m-lines), false: the best one only
  std::string m_strWhepAudioLang;
  int m_iDvrPriority;
  int m_iDvrLifetime;
  int m_iDvrDupdetect;
  bool m_bDvrPlayStatus;
  int m_iStreamReadChunkSizeKB;
  bool m_bIgnoreDuplicateSchedules;
  bool m_bDvrUseBackendFolderCreation;
  int m_streamStalledThreshold; // seconds
};

} // namespace tvheadend
