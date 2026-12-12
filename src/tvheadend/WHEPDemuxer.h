/*
 *  Live TV demuxer using the WHEP (WebRTC) transport instead of HTSP.
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include "IHTSPDemuxPacketHandler.h"

#ifdef HTS_ENABLE_WHEP
#include "WHEPTransport.h"
#endif

#include "kodi/addon-instance/PVR.h"
#include "kodi/addon-instance/pvr/Stream.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace tvheadend
{

class InstanceSettings;

#ifndef HTS_ENABLE_WHEP
/// Without WebRTC (ENABLE_WHEP=OFF, e.g. Windows) the transport is never selected
/// (InstanceSettings::UseWHEP() is false): this stand-in only lets the HTSP code compile unchanged.
class WHEPDemuxer
{
public:
  WHEPDemuxer(const std::shared_ptr<InstanceSettings>&,
              IHTSPDemuxPacketHandler&,
              std::function<std::string()>,
              std::function<std::string()>)
  {
  }
  bool Open(const std::string&) { return false; }
  void Prepare(const std::vector<std::string>&) {}
  void Close() {}
  void ExpireIdle(int) {}
  void Shutdown() {}
  DEMUX_PACKET* Read() { return nullptr; }
  void Flush() {}
  void Abort() {}
  bool Aborted() const { return false; }
  PVR_ERROR CurrentStreams(std::vector<kodi::addon::PVRStreamProperties>&)
  {
    return PVR_ERROR_NOT_IMPLEMENTED;
  }
  bool CanTimeshift() { return false; }
  void SetSpeed(int) {}
  void PauseStream(bool) {}
  bool SeekTime(double, bool, double&) { return false; }
  PVR_ERROR GetStreamTimes(kodi::addon::PVRStreamTimes&) { return PVR_ERROR_NOT_IMPLEMENTED; }
  int64_t TimeshiftBehindLiveMs() { return 0; }
  bool SeekToWallTime(int64_t) { return false; }
  bool IsRealTimeStream() { return false; }
  bool IsTimeshifting() { return false; }
  PVR_ERROR CurrentSignal(kodi::addon::PVRSignalStatus&) { return PVR_ERROR_NOT_IMPLEMENTED; }
  PVR_ERROR CurrentDescrambleInfo(kodi::addon::PVRDescrambleInfo&)
  {
    return PVR_ERROR_NOT_IMPLEMENTED;
  }
  void Retune() {}
  std::string LastError() { return {}; }
  bool SelectAudioTrack(int) { return false; }
};
#else
class WHEPDemuxer
{
public:
  /// ticketProvider: returns a WHEP ticket (HTSP getTicket whep=1), empty if
  /// unsupported/unavailable
  WHEPDemuxer(const std::shared_ptr<InstanceSettings>& settings,
              IHTSPDemuxPacketHandler& pktHandler,
              std::function<std::string()> ticketProvider,
              std::function<std::string()> webRootProvider);
  ~WHEPDemuxer();

  /// The HTTP client for the https:// signalling (Kodi's VFS, with Kodi's CA bundle). Without one
  /// the transport's own OpenSSL client is used (host tests). http:// always uses the transport's
  /// client.
  void SetHttpFn(whep::HttpFn fn) { m_httpFn = std::move(fn); }
  /// Tune the channel (number as shown by tvheadend, "N" or "N.M"). Creates the session if needed.
  /// Returns false if the transport cannot be used (the caller falls back to HTSP).
  bool Open(const std::string& channel);
  /// Ask the server to keep these channels (numbers as for Open, max 2) ready for a quick zap.
  void Prepare(const std::vector<std::string>& channels);
  /// End the subscription but keep the session for the next zap.
  void Close();
  /// Close the session (DELETE) if it has been idle for at least idleSecs.
  void ExpireIdle(int idleSecs);
  /// Close the session now.
  void Shutdown();

  DEMUX_PACKET* Read();
  void Flush();
  void Abort();
  /// An Abort() came in since the last Open(): the caller must not fall back to another transport.
  bool Aborted() const { return m_aborted; }
  PVR_ERROR CurrentStreams(std::vector<kodi::addon::PVRStreamProperties>& streams);

  // timeshift (pause / seek / trick play of the live stream), only with a server timeshift buffer
  bool CanTimeshift();
  /// speed: Kodi's DVD_PLAYSPEED (1000 normal, 0 pause)
  void SetSpeed(int speed);
  void PauseStream(bool paused);
  bool SeekTime(double timeMs, bool backwards, double& startPts);
  PVR_ERROR GetStreamTimes(kodi::addon::PVRStreamTimes& times);
  /// How far the timeshift buffer of the playing channel reaches back from the live edge (ms), 0:
  /// no buffer
  int64_t TimeshiftBehindLiveMs();
  /// EPG catch-up: move the live stream to the wall clock time utc (inside the timeshift buffer);
  /// Kodi is told with a stream change, as after a buffer overflow
  bool SeekToWallTime(int64_t utc);
  bool IsRealTimeStream();
  bool IsTimeshifting();
  /// Last "signal" / "descramble" events of the server for the playing channel, in the HTSP mapping
  /// (as HTSPDemuxer::CurrentSignal / CurrentDescrambleInfo)
  PVR_ERROR CurrentSignal(kodi::addon::PVRSignalStatus& sig);
  PVR_ERROR CurrentDescrambleInfo(kodi::addon::PVRDescrambleInfo& info);
  /// Re-tune the playing channel: a new session (the supervisor reconnects it)
  void Retune();
  /// Reason of the last failed Open() (for the notification that tells why HTSP is used)
  std::string LastError();
  /// Switch the audio track (server stream index). Kodi's PVR API has no call telling the addon
  /// which stream the user picked, so this is only reachable from the addon itself (preferred
  /// language).
  bool SelectAudioTrack(int index);

private:
  /// marks a control operation (tune / seek / pause / speed) in flight: the media watchdog waits
  struct CtlGuard;
  std::shared_ptr<whep::WHEPTransport> Tr() const
  {
    std::lock_guard<std::mutex> lk(m_trMutex);
    return m_tr;
  }
  void SetTr(std::shared_ptr<whep::WHEPTransport> t)
  {
    std::lock_guard<std::mutex> lk(m_trMutex);
    m_tr = std::move(t);
  }
  /// the streaming profile for the server, "auto" if none is set
  std::string StreamProfile() const;
  void ShutdownLocked(); ///< needs m_sessionMutex, the supervisor stopped
  bool EnsureTimeshift(const std::shared_ptr<whep::WHEPTransport>& tr);
  void PushStreamChange(); ///< needs m_mutex
  uint64_t SpsHash(const whep::EsPacket& p) const;
  void OnPacket(whep::EsPacket&& pkt);
  void OnStart(const whep::StartEvent& ev);
  void OnStop(const std::string& reason);
  void OnAudioSet(const std::vector<whep::AudioStream>& set);
  uint32_t PidOfMid(const std::string& mid);
  std::string AudioSig() const;
  /// the audio streams changed: Kodi is told once the set has been quiet for a moment
  void ScheduleAudioChange();
  void OnLog(int level, const std::string& msg);
  bool StartSession(const std::string& firstChannel, std::string& error, bool quick = false);
  /// needs m_sessionMutex
  bool OpenLocked(const std::string& channel, bool forceNew, std::string& error);
  // supervisor: watches the session of an open live stream and reconnects it (server restart, lost
  // connection, ICE / DTLS / control channel failure, no media) without ever blocking Kodi's
  // DemuxRead
  void StartSupervisor();
  void StopSupervisor();
  void SupervisorLoop();
  /// until the server is back (or the supervisor is stopped)
  bool Reconnect(const std::string& why);
  bool SupSleep(int ms, bool abortable = false);
  bool Tune(const std::string& channel, bool& cold, std::string& error);
  void ResetStream();
  bool WaitForMedia(int timeoutMs, bool allowReconnect, bool& codecMismatch);
  void BuildStreams(const whep::EsPacket& video, uint64_t spsHash = 0);
  void RebuildStreams();
  void Push(DEMUX_PACKET* pkt);
  void ClearBuffer();

  std::shared_ptr<InstanceSettings> m_settings;
  IHTSPDemuxPacketHandler& m_pkt;
  whep::HttpFn m_httpFn;

  std::mutex m_sessionMutex; // Open/Close/Shutdown
  // guards the pointer only: every user works on a copy (a reconnect replaces it at any time)
  mutable std::mutex m_trMutex;
  std::shared_ptr<whep::WHEPTransport> m_tr;
  std::string m_channel;
  std::function<std::string()> m_ticketProvider;
  std::function<std::string()> m_webRootProvider;

  std::mutex m_mutex; // buffer + stream state
  std::condition_variable m_cv;
  std::deque<DEMUX_PACKET*> m_buf;
  size_t m_bufBytes = 0;
  std::vector<kodi::addon::PVRStreamProperties> m_streams;
  bool m_accepting = false;
  bool m_streamsReady = false;
  bool m_dropVideoUntilKey = false;
  uint32_t m_openEpoch = 0;
  uint32_t m_epoch = 0;
  int m_width = 0, m_height = 0;
  float m_aspect = 0.0f;
  int m_fpsRate = 0, m_fpsScale = 0;
  whep::Codec m_codec = whep::Codec::Unknown;
  // audio (Kodi stream) state
  /// the server's list (start event), only used without renegotiation
  std::vector<whep::AudioTrack> m_tracks;
  int m_audioIndex = -1; ///< track the server sends first (start event)
  /// the audio tracks (one Kodi stream each), best first; from the transport (start event: the
  /// fast-start track, then the m-lines taken by the answer), the channel count is refined from the
  /// bit stream
  std::vector<whep::AudioStream> m_aset;
  /// subtitles / teletext / AIT of the MP2T track (start event)
  std::vector<whep::DataStream> m_dataStreams;
  void OnData(whep::EsPacket&& p); ///< needs m_mutex
  std::string m_audioSig; ///< signature of the audio streams in m_streams (pid, codec, language)
  /// ... of the audio streams Kodi was last told about (a difference is a stream change)
  std::string m_signalledSig;
  /// earliest time the audio stream change is signalled (debounce)
  std::chrono::steady_clock::time_point m_changeDue;
  /// stable Kodi stream id per SDP mid (for the whole session)
  std::map<std::string, uint32_t> m_midPid;
  std::map<std::string, std::set<int>> m_midLogged;
  bool m_firstAudioLogged = false, m_firstVideoLogged = false;
  bool m_subTimeshift = false;
  bool m_langApplied = false;
  bool m_noVideoStart = false; ///< the server's start event had no video (radio, or codec mismatch)
  bool m_audioOnly = false;
  bool m_videoStartPending = false; ///< a seek is out: the first video keyframe sets m_videoStart
  bool m_loggedCan = false;
  int m_loggedTimeshifting = -1, m_loggedRealTime = -1;
  std::chrono::steady_clock::time_point m_lastTimesLog;
  /// first video timestamp of the stream: earlier audio is dropped
  int64_t m_videoStart = whep::NOPTS;
  std::atomic<bool> m_failed{false};
  std::atomic<bool> m_aborted{false};
  std::atomic<time_t> m_idleSince{0};
  std::atomic<bool> m_active{false};

  std::thread m_supThread;
  std::mutex m_supMutex;
  std::condition_variable m_supCv;
  std::atomic<bool> m_supStop{false};
  std::atomic<bool> m_reconnecting{false};
  // control operations in flight (the media watchdog is suppressed meanwhile)
  std::atomic<int> m_ctlBusy{0};
  // serialises StopSupervisor / StartSupervisor (join vs assignment of m_supThread)
  std::mutex m_supCtlMutex;
  // audio track the supervisor selects (start event callback -> supervisor thread)
  std::atomic<int> m_pendingLang{-1};
  // video geometry Kodi was last told about: a change of it needs a fresh Kodi stream object (see
  // OnPacket)
  uint32_t m_videoPid = 1000;
  bool m_geomKnown = false;
  whep::Codec m_geomCodec = whep::Codec::Unknown;
  int m_geomW = 0, m_geomH = 0, m_geomFpsRate = 0, m_geomFpsScale = 0;
  float m_geomAspect = 0.0f;
  uint64_t m_geomSps = 0;
  // GetStreamTimes: wall clock time of stream time 0, latched (see GetStreamTimes)
  std::mutex m_anchorMutex;
  bool m_anchorValid = false;
  double m_anchor = 0.0;
  uint32_t m_anchorEpoch = 0;
  std::chrono::steady_clock::time_point m_speedChangeAt;
  // guarded by m_mutex: tell Kodi about the new session before its packets
  bool m_pendingStreamChange = false;
  std::mutex m_prepMutex;
  // last Prepare() list, re-sent to the new session (m_prepMutex)
  std::vector<std::string> m_prepared;
  // NowUs() of the last successful (re)open: base of the media watchdog
  std::atomic<int64_t> m_sessionUpUs{0};
  int64_t m_lastProbeUs = 0; // supervisor thread only
  std::atomic<bool> m_retune{false};
  std::mutex m_infoMutex; // last signal / descramble event, last error
  whep::SignalEvent m_sig;
  bool m_sigValid = false;
  whep::DescrambleEvent m_desc;
  bool m_descValid = false;
  std::string m_lastError;
};
#endif // HTS_ENABLE_WHEP

} // namespace tvheadend
