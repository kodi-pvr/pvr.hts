// Host test stub of the addon's InstanceSettings (only what WHEPDemuxer uses).
#pragma once
#include <string>
namespace tvheadend
{
class InstanceSettings
{
public:
  std::string host = "127.0.0.1", user, pass, lang, profile;
  int port = 9981;
  bool encrypt = true, allTracks = true, https = false;
  bool GetUseHTTPS() const { return https; }
  bool tls = false, tlsVerify = true;
  std::string tlsPem;
  bool GetUseTLS() const { return tls; }
  bool GetTlsVerify() const { return tlsVerify; }
  std::string GetTlsTrustedPem() const { return tlsPem; }
  std::string GetHostname() const { return host; }
  int GetPortHTTP() const { return port; }
  std::string GetUsername() const { return user; }
  std::string GetPassword() const { return pass; }
  bool WhepEncrypt() const { return encrypt; }
  bool bwa = true;
  bool WhepBandwidthAdaptation() const { return bwa; }
  bool WhepAudioTracks() const { return allTracks; }
  std::string WhepAudioLang() const { return lang; }
  std::string GetStreamingProfile() const { return profile; }
};
} // namespace tvheadend
