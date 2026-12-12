/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "WHEPDemuxer.h"

#include "InstanceSettings.h"
#include "utilities/Logger.h"

#include "kodi/General.h"
#include "kodi/addon-instance/PVR.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstring>
#include <ctime>
#include <thread>

using namespace tvheadend;
using namespace tvheadend::utilities;

namespace
{
// stream ids of the two WHEP streams (the same id range as the HTSP streams)
// the video stream alternates between PID_VIDEO and PID_VIDEO + 1 (see OnPacket)
constexpr uint32_t PID_VIDEO = 1000;
constexpr uint32_t PID_AUDIO_BASE = 1100; // audio m-line "audio" = 1100, "tvh-aN" = 1100 + N
// subtitles, teletext, AIT of the MP2T track: 2000 + the PID of the transport stream
constexpr uint32_t PID_DATA_BASE = 2000;
// prepared tune: no keyframe within this time after the reply: give up (HTSP fallback)
constexpr int START_TIMEOUT_MS = 3000;
// cold tune: transcoded or unprepared channels need up to ~2 s for a keyframe
constexpr int START_TIMEOUT_COLD_MS = 5000;
// while the server reports progress for the tune (event "status"): wait this long at most
constexpr int TUNE_WAIT_CAP_MS = whep::WHEPTransport::kTuneWaitCapMs;
// no RTP packet for this long (not paused): the session is dead
constexpr int64_t NO_MEDIA_US = 5000000;
constexpr int64_t SUSPECT_US = 2000000; // no RTP for this long: probe the server
constexpr int PROBE_TIMEOUT_MS = 1000;
constexpr int PING_TIMEOUT_MS = 3000;
// video can run ~2.5 s ahead of the audio clock // live: never let latency build up
constexpr size_t MAX_BUFFER_BYTES = 24 * 1024 * 1024;

inline double TicksToDvd(int64_t ticks90k)
{
  return static_cast<double>(ticks90k) * STREAM_TIME_BASE / 90000.0;
}
} // namespace

// control operation in flight (tune / seek / pause / speed, which can take seconds without RTP):
// the media watchdog does not run meanwhile; when it ends the watchdog's timer starts anew
struct WHEPDemuxer::CtlGuard
{
  WHEPDemuxer& d;
  explicit CtlGuard(WHEPDemuxer& dm) : d(dm) { d.m_ctlBusy++; }
  ~CtlGuard()
  {
    d.m_sessionUpUs = whep::WHEPTransport::NowUs();
    d.m_ctlBusy--;
  }
};

WHEPDemuxer::WHEPDemuxer(const std::shared_ptr<InstanceSettings>& settings,
                         IHTSPDemuxPacketHandler& pktHandler,
                         std::function<std::string()> ticketProvider,
                         std::function<std::string()> webRootProvider)
  : m_settings(settings),
    m_pkt(pktHandler),
    m_ticketProvider(std::move(ticketProvider)),
    m_webRootProvider(std::move(webRootProvider))
{
}

WHEPDemuxer::~WHEPDemuxer()
{
  Shutdown();
}

void WHEPDemuxer::OnLog(int level, const std::string& msg)
{
  LogLevel l = level <= 0   ? LogLevel::LEVEL_ERROR
               : level == 1 ? LogLevel::LEVEL_WARNING
               : level == 2 ? LogLevel::LEVEL_INFO
                            : LogLevel::LEVEL_DEBUG;
  Logger::Log(l, "whep: %s", msg.c_str());
}

std::string WHEPDemuxer::StreamProfile() const
{
  const std::string p = m_settings->GetStreamingProfile();
  return p.empty() ? "auto" : p;
}

void WHEPDemuxer::ResetStream()
{
  {
    std::lock_guard<std::mutex> lk(m_infoMutex);
    m_sigValid = m_descValid = false;
  }
  std::lock_guard<std::mutex> lk(m_mutex);
  m_accepting = false;
  m_streamsReady = false;
  m_dropVideoUntilKey = false;
  m_streams.clear();
  m_aset.clear();
  m_dataStreams.clear();
  m_audioSig.clear();
  m_signalledSig.clear();
  m_openEpoch = 0;
  m_epoch = 0;
  m_codec = whep::Codec::Unknown;
  m_noVideoStart = false;
  m_audioOnly = false;
  m_videoStart = whep::NOPTS;
  m_videoStartPending = false;
  m_pendingLang = -1;
  ClearBuffer();
  {
    std::lock_guard<std::mutex> al(m_anchorMutex);
    m_anchorValid = false; // a new subscription: new stream time domain
  }
}

// New session, the first channel is subscribed by the POST (/whep/channel/<n>): the server starts
// with H265 when that channel is HEVC and passes it through, and there is no separate tune round
// trip. The answer lists H264 and H265 (when offered): later tunes switch the payload type, a new
// session is not needed for another codec.
bool WHEPDemuxer::StartSession(const std::string& firstChannel, std::string& error, bool quick)
{
  if (auto old = Tr())
  {
    old->Close();
    SetTr(nullptr);
  }
  whep::Config cfg;
  const bool v6 = m_settings->GetHostname().find(':') != std::string::npos;
  cfg.baseUrl = std::string(m_settings->GetUseHTTPS() ? "https://" : "http://") + (v6 ? "[" : "") +
                m_settings->GetHostname() + (v6 ? "]" : "") + ":" +
                std::to_string(m_settings->GetPortHTTP());
  if (m_settings->GetUseHTTPS())
  {
    cfg.tlsVerify = m_settings->GetTlsVerify();
    // trusted server certificate: the built-in client verifies with it
    cfg.caFile = m_settings->GetTlsTrustedPem();
  }
  if (m_settings->GetUseHTTPS())
    // Kodi's VFS: its CA bundle and network settings (empty: the transport's own TLS client)
    cfg.http = m_httpFn;
  if (m_webRootProvider)
    cfg.baseUrl += m_webRootProvider();
  cfg.user = m_settings->GetUsername();
  cfg.pass = m_settings->GetPassword();
  cfg.channelPost = true;
  cfg.profile = StreamProfile();
  cfg.ticketProvider = m_ticketProvider;
  cfg.bandwidthAdaptation = m_settings->WhepBandwidthAdaptation();
  // both codecs in the offer: the answer has both, the server passes each channel through
  cfg.offerH265 = m_settings->WhepOfferH265();
  cfg.renegotiation = true;
  if (quick)
  {
    // reconnect attempts: a dead server must not hold up the next try (or Kodi closing the stream)
    // for long
    cfg.httpTimeoutMs = 2500;
    cfg.connectTimeoutMs = 3000;
  }
  // Kodi closes the stream / aborts (or the supervisor is stopped): a POST or connection wait ends
  // within ~50 ms
  cfg.cancel = [this] { return m_aborted.load() || m_supStop.load(); };
  cfg.audioAllTracks = m_settings->WhepAudioTracks();
  cfg.audioLang = m_settings->WhepAudioLang();
  if (cfg.audioLang.empty())
    cfg.audioLang = kodi::GetLanguage(LANG_FMT_ISO_639_2, false); // Kodi's language
  m_failed = false;
  ResetStream();
  {
    // no stale media in a new session: accept from the start (the first media may precede Open's
    // return)
    std::lock_guard<std::mutex> lk(m_mutex);
    m_accepting = true;
  }
  auto tr = std::make_shared<whep::WHEPTransport>(cfg);
  tr->SetPacketCallback([this](whep::EsPacket&& p) { OnPacket(std::move(p)); });
  tr->SetStartCallback([this](const whep::StartEvent& e) { OnStart(e); });
  tr->SetStopCallback([this](const std::string& r) { OnStop(r); });
  tr->SetStatusCallback(
      [this](const whep::StatusEvent&)
      {
        std::lock_guard<std::mutex> lk(m_mutex); // a tune the server gave up wakes the waiting open
        m_cv.notify_all();
      });
  tr->SetAudioSetCallback([this](const std::vector<whep::AudioStream>& s) { OnAudioSet(s); });
  tr->SetLogCallback([this](int l, const std::string& m) { OnLog(l, m); });
  tr->SetSignalCallback(
      [this](const whep::SignalEvent& e)
      {
        std::lock_guard<std::mutex> lk(m_infoMutex);
        m_sig = e;
        m_sigValid = true;
      });
  tr->SetDescrambleCallback(
      [this](const whep::DescrambleEvent& e)
      {
        uint32_t openEpoch;
        {
          std::lock_guard<std::mutex> ml(m_mutex);
          openEpoch = m_openEpoch;
        }
        std::lock_guard<std::mutex> lk(m_infoMutex);
        if (e.epoch != 0 && openEpoch != 0 && e.epoch < openEpoch)
          return; // of the channel we left
        m_desc = e;
        m_descValid = true;
      });
  SetTr(tr); // before Open: the callbacks run during it
  if (!tr->Open(firstChannel, error))
  {
    tr->Close();
    SetTr(nullptr);
    return false;
  }
  return true;
}

// Tune in the running session, or start a session with the channel. cold: the server did not have
// the channel prepared (the first keyframe can take a while, e.g. transcoded channels).
bool WHEPDemuxer::Tune(const std::string& channel, bool& cold, std::string& error)
{
  auto tr = Tr();
  if (tr && tr->IsOpen() && !m_failed)
  {
    ResetStream();
    {
      std::lock_guard<std::mutex> lk(m_mutex);
      // the epoch of the new channel is higher than the current one: media of the old channel is
      // ignored
      m_openEpoch = tr->Epoch() + 1;
      m_accepting = true;
    }
    bool prepared = false;
    if (tr->Tune(channel, StreamProfile(), error, 3000, &prepared))
    {
      cold = !prepared;
      Logger::Log(LogLevel::LEVEL_DEBUG, "whep: channel %s tuned (%s)", channel.c_str(),
                  prepared ? "prepared" : "cold");
      return true;
    }
    Logger::Log(LogLevel::LEVEL_WARNING, "whep: tune of channel %s failed (%s), new session",
                channel.c_str(), error.c_str());
  }
  cold = true;
  return StartSession(channel, error);
}

bool WHEPDemuxer::WaitForMedia(int timeoutMs, bool allowReconnect, bool& codecMismatch)
{
  auto tr = Tr();
  std::unique_lock<std::mutex> lk(m_mutex);
  codecMismatch = false;
  // A server which answered with H.265 only cannot carry an H.264 channel (the start event has no
  // video): a new session (new POST) lets it choose the codec again. With both codecs in the answer
  // (the usual case) the server switches the payload type at the tune, there is no mismatch.
  auto mismatch = [&]
  {
    return allowReconnect && m_noVideoStart && !m_streamsReady && tr &&
           tr->SessionVideoCodec() == whep::Codec::H265 &&
           !tr->SessionOffersCodec(whep::Codec::H264);
  };
  // the server gave up on the tune (event "status" with progress false): nothing to wait for
  auto gaveUp = [&] { return tr && tr->TuneProgress() < 0; };
  auto done = [&]
  { return mismatch() || m_streamsReady || m_aborted || m_failed || m_supStop || gaveUp(); };
  // While the server reports progress for the tune (tuning, grace period, descrambler / tuner
  // retries), the wait goes on up to TUNE_WAIT_CAP_MS: HTSP would not be any faster (it has the
  // same descrambling). A server without status events is waited for timeoutMs.
  const auto t0 = std::chrono::steady_clock::now();
  auto deadline = t0 + std::chrono::milliseconds(timeoutMs);
  bool logged = false;
  for (;;)
  {
    m_cv.wait_until(lk, deadline, done);
    if (done())
      break;
    const auto now = std::chrono::steady_clock::now();
    if (now < deadline)
      continue;
    const auto cap = t0 + std::chrono::milliseconds(TUNE_WAIT_CAP_MS);
    if (!tr || tr->TuneProgress() <= 0 || now >= cap)
      break;
    if (!logged)
    {
      logged = true;
      Logger::Log(LogLevel::LEVEL_INFO,
                  "whep: no media after %d ms, the server reports: %s: waiting (up to %d ms)",
                  timeoutMs, tr->TuneStatusText().c_str(), TUNE_WAIT_CAP_MS);
    }
    deadline = std::min(cap, now + std::chrono::milliseconds(1000));
  }
  if (m_streamsReady)
    return true;
  codecMismatch = mismatch();
  return false;
}

void WHEPDemuxer::Prepare(const std::vector<std::string>& channels)
{
  {
    std::lock_guard<std::mutex> pl(m_prepMutex);
    if (channels.empty() && m_prepared.empty())
      return; // nothing prepared, nothing to withdraw: no command at all
    m_prepared = channels;
  }
  if (m_reconnecting)
    return; // re-sent to the new session
  std::lock_guard<std::mutex> sl(m_sessionMutex);
  auto tr = Tr();
  if (tr && tr->IsOpen() && !m_failed && m_active)
    tr->Prepare(channels);
}

bool WHEPDemuxer::Open(const std::string& channel)
{
  // An Abort() before this belonged to the previous stream (Kodi aborts a player that is closing);
  // one during it ends the open (Aborted() tells the caller not to fall back to another transport).
  m_aborted = false;
  StopSupervisor();
  bool ok;
  {
    std::lock_guard<std::mutex> sl(m_sessionMutex);
    m_idleSince = 0;
    m_channel = channel;
    {
      std::lock_guard<std::mutex> lk(m_mutex);
      m_pendingStreamChange = false;
    }
    std::string error;
    ok = OpenLocked(channel, false, error);
    if (!ok)
    {
      Logger::Log(m_aborted ? LogLevel::LEVEL_INFO : LogLevel::LEVEL_ERROR, "whep: channel %s: %s",
                  channel.c_str(), error.c_str());
      {
        std::lock_guard<std::mutex> lk(m_infoMutex);
        m_lastError = error;
      }
      // the session (if still there) is kept for the next try, but not forever
      m_active = false;
      m_idleSince = std::time(nullptr);
    }
  }
  if (ok)
  {
    {
      std::lock_guard<std::mutex> lk(m_infoMutex);
      m_lastError.clear();
    }
    StartSupervisor();
  }
  return ok;
}

// Tune (or new session) and wait for the first picture. Needs m_sessionMutex. forceNew: always a
// new session (reconnect: the old one is dead); a failure then closes the session instead of
// keeping it for the next try.
bool WHEPDemuxer::OpenLocked(const std::string& channel, bool forceNew, std::string& error)
{
  ResetStream();
  m_firstAudioLogged = m_firstVideoLogged = false;
  bool cold = true;
  if (forceNew)
  {
    {
      // announced before the first packet of the new session (Read hands it out as soon as the
      // streams are ready)
      std::lock_guard<std::mutex> lk(m_mutex);
      m_pendingStreamChange = true;
    }
    if (auto old = Tr())
    {
      old->Close();
      SetTr(nullptr);
    }
    if (!StartSession(channel, error, true))
      return false;
  }
  else if (!Tune(channel, cold, error))
    return false;
  bool mismatch = false;
  bool ok = WaitForMedia(cold ? START_TIMEOUT_COLD_MS : START_TIMEOUT_MS, true, mismatch);
  if (!ok && mismatch && !m_aborted && !m_supStop)
  {
    Logger::Log(LogLevel::LEVEL_INFO,
                "whep: channel %s is not H.265 but the session is: new session", channel.c_str());
    cold = true;
    if (!StartSession(channel, error))
      return false;
    ok = WaitForMedia(START_TIMEOUT_COLD_MS, false, mismatch);
  }
  if (!ok)
  {
    {
      std::lock_guard<std::mutex> lk(m_mutex);
      m_accepting = false;
    }
    std::string status;
    if (auto t = Tr())
      status = t->TuneProgress() ? t->TuneStatusText() : "";
    if (m_failed)
      error = "connection lost while waiting for the picture";
    else if (!status.empty())
    {
      // the server reported progress and either gave up or did not make it in time (a source
      // problem, not a transport one)
      error = "no media after tuning, the server reports: " + status;
      if (!m_aborted && !forceNew)
        Logger::Log(LogLevel::LEVEL_WARNING, "whep: no media after tuning channel %s: %s",
                    channel.c_str(), status.c_str());
    }
    else
    {
      error = "no media within " + std::to_string(cold ? START_TIMEOUT_COLD_MS : START_TIMEOUT_MS) +
              " ms after tuning";
      if (!m_aborted && !forceNew)
        Logger::Log(LogLevel::LEVEL_WARNING, "whep: no media within %d ms after tuning channel %s",
                    cold ? START_TIMEOUT_COLD_MS : START_TIMEOUT_MS, channel.c_str());
    }
    if (auto tr = Tr())
    {
      if (forceNew)
      {
        tr->Close();
        SetTr(nullptr);
      }
      else
        tr->Stop();
    }
    return false;
  }
  m_sessionUpUs = whep::WHEPTransport::NowUs();
  m_active = true;
  Logger::Log(LogLevel::LEVEL_INFO, "whep: channel %s streaming (%s %dx%d)", channel.c_str(),
              m_codec == whep::Codec::H265    ? "H265"
              : m_codec == whep::Codec::H264  ? "H264"
              : m_codec == whep::Codec::Mpeg2 ? "MPEG2"
                                              : "audio only",
              m_width, m_height);
  return true;
}

// ---------------------------------------------------------------- supervisor / reconnect
//
// While a live stream is open a thread watches the session. When it is lost (server restart or
// crash, network drop, ICE / DTLS / control channel failure, no media for NO_MEDIA_US) it sets up a
// new session on the same channel, again and again with a growing delay until the server is back.
// Kodi's demux thread is never blocked by that: Read() hands out empty packets meanwhile. The new
// session is announced with a stream change before its first packet (the same as the HTSP demuxer,
// which re-subscribes after a server reconnect: Kodi re-reads the stream list, re-opens its
// decoders and restarts its A/V clock), the timeshift buffer of the old session is gone: the stream
// continues at live and GetStreamTimes reports the new buffer.

void WHEPDemuxer::StartSupervisor()
{
  StopSupervisor();
  std::lock_guard<std::mutex> lk(m_supCtlMutex);
  m_supStop = false;
  m_supThread = std::thread([this] { SupervisorLoop(); });
}

// m_supStop belongs to the supervisor's life cycle only (Abort() has its own flag, m_aborted, so
// that it cannot be lost here); m_supCtlMutex serialises the join against the assignment of the
// thread
void WHEPDemuxer::StopSupervisor()
{
  std::lock_guard<std::mutex> lk(m_supCtlMutex);
  m_supStop = true;
  m_supCv.notify_all();
  m_cv.notify_all(); // a waiting open
  if (m_supThread.joinable())
    m_supThread.join();
  m_supStop = false;
}

// sleep that ends early when the supervisor is stopped (abortable: or Kodi aborted), true: stopped
// / aborted
bool WHEPDemuxer::SupSleep(int ms, bool abortable)
{
  std::unique_lock<std::mutex> lk(m_supMutex);
  m_supCv.wait_for(lk, std::chrono::milliseconds(ms), [this, abortable]
                   { return m_supStop.load() || (abortable && m_aborted.load()); });
  return m_supStop || (abortable && m_aborted);
}

void WHEPDemuxer::SupervisorLoop()
{
  while (!SupSleep(200))
  {
    if (!m_active || m_reconnecting || m_aborted)
      continue;
    // a copy: a reconnect (this thread) replaces m_tr, Kodi's calls use it too
    std::shared_ptr<whep::WHEPTransport> tr = Tr();
    if (!tr)
      continue;
    const int lang = m_pendingLang.exchange(-1);
    if (lang >= 0)
      // the preferred audio language (start event), not from the control channel's callback
      SelectAudioTrack(lang);
    std::string why;
    const int64_t now = whep::WHEPTransport::NowUs();
    if (m_retune.exchange(false))
      why = "re-tune requested";
    else if (m_failed || !tr->IsOpen())
      why = "connection lost";
    else if (m_ctlBusy == 0)
    {
      const whep::TimeshiftInfo ti = tr->GetTimeshift();
      // paused timeshift: no media is expected
      const bool serverPaused = ti.available && ti.speed == 0;
      const int64_t last = std::max<int64_t>(tr->LastRtpUs(), m_sessionUpUs);
      if (!serverPaused)
      {
        if (now - last > NO_MEDIA_US)
          why = "no media for " + std::to_string((now - last) / 1000000) + " s";
        else if (now - last > SUSPECT_US && now - m_lastProbeUs > SUSPECT_US)
        {
          // media stopped: is the server there at all? (a dead one is noticed sooner than by the
          // watchdog)
          m_lastProbeUs = now;
          if (!tr->Ping(PROBE_TIMEOUT_MS))
            why = "no media for " + std::to_string((now - last) / 1000000) +
                  " s and the server does not answer";
        }
      }
      else if (now - m_lastProbeUs > NO_MEDIA_US)
      {
        // nothing is expected from the server while paused: ask it, to notice that it is gone
        m_lastProbeUs = now;
        if (!tr->Ping(PING_TIMEOUT_MS))
          why = "no answer from the server while paused";
      }
    }
    if (!why.empty())
      Reconnect(why);
  }
}

bool WHEPDemuxer::Reconnect(const std::string& why)
{
  static const int delays[] = {250, 500, 1000, 2000, 4000};
  const auto t0 = std::chrono::steady_clock::now();
  const std::string channel = m_channel;
  m_reconnecting = true;
  m_failed = true;
  Logger::Log(LogLevel::LEVEL_WARNING, "whep: %s, reconnecting channel %s", why.c_str(),
              channel.c_str());
  int attempt = 0;
  bool ok = false;
  while (!m_supStop && !m_aborted)
  {
    attempt++;
    std::string error;
    {
      std::unique_lock<std::mutex> sl(m_sessionMutex, std::defer_lock);
      while (!sl.try_lock())
        if (SupSleep(20, true))
          break;
      if (m_supStop || m_aborted)
        break;
      ok = OpenLocked(channel, true, error);
    }
    if (ok)
      break;
    m_failed = true;
    const int delay = attempt <= 5 ? delays[attempt - 1] : 5000;
    Logger::Log(LogLevel::LEVEL_INFO, "whep: reconnect attempt %d (%.1f s): %s, next try in %.2f s",
                attempt,
                std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(),
                error.c_str(), delay / 1000.0);
    if (SupSleep(delay, true))
      break;
  }
  if (ok)
  {
    std::vector<std::string> prepared;
    {
      std::lock_guard<std::mutex> pl(m_prepMutex);
      prepared = m_prepared;
    }
    if (auto tr = Tr())
      if (!prepared.empty())
        tr->Prepare(prepared);
    Logger::Log(LogLevel::LEVEL_INFO, "whep: reconnected after %.1f s, %d attempt%s",
                std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(),
                attempt, attempt == 1 ? "" : "s");
    m_lastProbeUs = 0;
  }
  m_reconnecting = false;
  m_cv.notify_all();
  return ok;
}

void WHEPDemuxer::Retune()
{
  if (m_active)
    m_retune = true; // the supervisor builds a new session within 200 ms
}

std::string WHEPDemuxer::LastError()
{
  std::lock_guard<std::mutex> lk(m_infoMutex);
  return m_lastError;
}

// Same mapping as HTSPDemuxer::CurrentSignal (feSNR / feSignal are the relative values 0..65535, a
// value in dB (feAbsolute...) and -2 "not available" are not shown). The adapter / service names of
// the HTSP source info are not part of the WHEP events.
PVR_ERROR WHEPDemuxer::CurrentSignal(kodi::addon::PVRSignalStatus& sig)
{
  std::lock_guard<std::mutex> lk(m_infoMutex);
  if (!m_sigValid)
    return PVR_ERROR_NO_ERROR;
  const whep::SignalEvent& e = m_sig;
  if (e.snr != -2 && e.snrScale == 1)
    sig.SetSNR(e.snr);
  if (e.signal != -2 && e.signalScale == 1)
    sig.SetSignal(e.signal);
  if (e.ber != -2)
    sig.SetBER(e.ber);
  if (e.unc != -2)
    sig.SetUNC(e.unc);
  return PVR_ERROR_NO_ERROR;
}

PVR_ERROR WHEPDemuxer::CurrentDescrambleInfo(kodi::addon::PVRDescrambleInfo& info)
{
  std::lock_guard<std::mutex> lk(m_infoMutex);
  if (!m_descValid)
    return PVR_ERROR_NO_ERROR;
  info.SetPID(m_desc.pid);
  info.SetCAID(m_desc.caid);
  info.SetProviderID(m_desc.provid);
  info.SetECMTime(m_desc.ecmtime); // milliseconds, as in HTSP
  info.SetHops(m_desc.hops);
  info.SetCardSystem(m_desc.cardsystem);
  info.SetReader(m_desc.reader);
  info.SetFrom(m_desc.from);
  info.SetProtocol(m_desc.protocol);
  return PVR_ERROR_NO_ERROR;
}

void WHEPDemuxer::Close()
{
  StopSupervisor();
  std::lock_guard<std::mutex> sl(m_sessionMutex);
  {
    std::lock_guard<std::mutex> lk(m_mutex);
    m_accepting = false;
    m_streamsReady = false;
    m_streams.clear();
    ClearBuffer();
  }
  m_cv.notify_all();
  if (auto tr = Tr())
    if (m_active)
      tr->Stop();
  m_active = false;
  m_idleSince = std::time(nullptr);
}

// Called by a timer thread. The decision is taken under m_sessionMutex: a zap (Open) which got in
// between is not shut down with the idle session (it holds the mutex while it sets the session up,
// and it clears m_idleSince / sets m_active before it releases it).
void WHEPDemuxer::ExpireIdle(int idleSecs)
{
  std::lock_guard<std::mutex> sl(m_sessionMutex);
  const time_t since = m_idleSince;
  if (m_active || since == 0 || std::time(nullptr) - since < idleSecs)
    return;
  Logger::Log(LogLevel::LEVEL_DEBUG, "whep: idle for %d s, closing the session", idleSecs);
  ShutdownLocked(); // no supervisor runs while the stream is not open
}

void WHEPDemuxer::Shutdown()
{
  StopSupervisor();
  std::lock_guard<std::mutex> sl(m_sessionMutex);
  ShutdownLocked();
}

void WHEPDemuxer::ShutdownLocked()
{
  {
    std::lock_guard<std::mutex> lk(m_mutex);
    m_accepting = false;
    ClearBuffer();
  }
  m_cv.notify_all();
  if (auto tr = Tr())
  {
    tr->Close();
    SetTr(nullptr);
  }
  m_active = false;
  m_idleSince = 0;
}

void WHEPDemuxer::ClearBuffer()
{
  for (DEMUX_PACKET* p : m_buf)
    m_pkt.FreeDemuxPacket(p);
  m_buf.clear();
  m_bufBytes = 0;
}

void WHEPDemuxer::Abort()
{
  // ends a reconnect / open in progress (Kodi closes the stream); only the next Open() clears it
  m_aborted = true;
  m_supCv.notify_all();
  m_cv.notify_all();
}

void WHEPDemuxer::Flush()
{
  std::lock_guard<std::mutex> lk(m_mutex);
  ClearBuffer();
}

PVR_ERROR WHEPDemuxer::CurrentStreams(std::vector<kodi::addon::PVRStreamProperties>& streams)
{
  std::lock_guard<std::mutex> lk(m_mutex);
  streams = m_streams;
  return PVR_ERROR_NO_ERROR;
}

namespace
{
std::string KodiCodecOfPacket(whep::Codec c)
{
  switch (c)
  {
    case whep::Codec::Mpa:
      return "MP2";
    case whep::Codec::Ac3:
      return "AC3";
    case whep::Codec::Eac3:
      return "EAC3";
    case whep::Codec::Aac:
    case whep::Codec::Latm:
      return "AAC";
    case whep::Codec::Opus:
      return "OPUS";
    default:
      return "";
  }
}
} // namespace

// the Kodi stream list from the current state: video (if any) and one audio stream per track taken
void WHEPDemuxer::RebuildStreams()
{
  m_streams.clear();
  if (m_codec != whep::Codec::Unknown)
  {
    // The parameter sets (H.264 SPS/PPS, H.265 VPS/SPS/PPS) travel in-band in front of every
    // keyframe (the transport adds them when the server leaves them out); Kodi's demuxer client
    // parses them from the stream, the addon API has no extradata field.
    kodi::addon::PVRCodec vc = m_pkt.GetCodecByName(
        m_codec == whep::Codec::H265 ? "HEVC"
                                     : (m_codec == whep::Codec::Mpeg2 ? "MPEG2VIDEO" : "H264"));
    if (vc.GetCodecType() != PVR_CODEC_TYPE_UNKNOWN)
    {
      kodi::addon::PVRStreamProperties v;
      v.SetCodecType(vc.GetCodecType());
      v.SetCodecId(vc.GetCodecId());
      v.SetPID(m_videoPid);
      v.SetWidth(static_cast<unsigned>(m_width));
      v.SetHeight(static_cast<unsigned>(m_height));
      v.SetAspect(m_aspect); // display aspect (sample aspect ratio applied), 0: let Kodi derive it
      if (m_fpsRate > 0 && m_fpsScale > 0)
      {
        v.SetFPSRate(m_fpsRate);
        v.SetFPSScale(m_fpsScale);
      }
      m_streams.emplace_back(std::move(v));
    }
  }
  // one Kodi stream per audio track (m-line), best first: Kodi's default selection takes the first
  // one of the preferred language. The stream id is stable per mid, so that a track which stays
  // keeps its player stream when the set changes. (The PVR stream API has no title / flags: only
  // codec, channels, rate and language reach Kodi's audio menu.)
  for (const auto& t : m_aset)
  {
    const std::string name = KodiCodecOfPacket(t.codec);
    if (name.empty())
      continue;
    kodi::addon::PVRCodec ac = m_pkt.GetCodecByName(name);
    if (ac.GetCodecType() == PVR_CODEC_TYPE_UNKNOWN)
      continue;
    kodi::addon::PVRStreamProperties a;
    a.SetCodecType(ac.GetCodecType());
    a.SetCodecId(ac.GetCodecId());
    a.SetPID(PidOfMid(t.mid));
    a.SetChannels(t.channels > 0 ? t.channels : 2);
    a.SetSampleRate(t.sampleRate > 0 ? t.sampleRate : 48000);
    if (!t.lang.empty())
      a.SetLanguage(t.lang.substr(0, 3));
    m_streams.emplace_back(std::move(a));
  }
  // DVB subtitles, teletext and the HbbTV AIT of the MP2T track, as HTSPDemuxer lists them (codec
  // names DVBSUB, TELETEXT, HBBTV; a name Kodi does not know - HBBTV - gives no stream there
  // either)
  for (const auto& d : m_dataStreams)
  {
    if (m_streams.size() >= PVR_STREAM_MAX_STREAMS)
      break;
    const char* name = d.kind == whep::DataStream::Subtitle
                           ? "DVBSUB"
                           : (d.kind == whep::DataStream::Teletext ? "TELETEXT" : "HBBTV");
    kodi::addon::PVRCodec dc = m_pkt.GetCodecByName(name);
    if (dc.GetCodecType() == PVR_CODEC_TYPE_UNKNOWN)
      continue;
    kodi::addon::PVRStreamProperties s;
    s.SetCodecType(dc.GetCodecType());
    s.SetCodecId(dc.GetCodecId());
    s.SetPID(PID_DATA_BASE + static_cast<uint32_t>(d.pid));
    if (d.kind == whep::DataStream::Subtitle)
    {
      // composition_page_id (low 16 bits) and ancillary_page_id (high 16 bits), as for HTSP
      s.SetSubtitleInfo((d.compositionId & 0xffff) | ((d.ancillaryId & 0xffff) << 16));
      if (!d.lang.empty())
        s.SetLanguage(d.lang.substr(0, 3));
    }
    else if (d.kind == whep::DataStream::Teletext && !d.pages.empty() &&
             !d.pages.front().lang.empty())
      s.SetLanguage(d.pages.front().lang.substr(0, 3));
    m_streams.emplace_back(std::move(s));
  }
  m_audioSig = AudioSig();
}

// stream id of the audio m-line: "audio" 1100, "tvh-aN" 1100 + N, anything else from 1200 up
uint32_t WHEPDemuxer::PidOfMid(const std::string& mid)
{
  auto it = m_midPid.find(mid);
  if (it != m_midPid.end())
    return it->second;
  uint32_t pid;
  if (mid == "audio")
    pid = PID_AUDIO_BASE;
  else if (mid.compare(0, 5, "tvh-a") == 0 && std::atoi(mid.c_str() + 5) > 0 &&
           std::atoi(mid.c_str() + 5) < 90)
    pid = PID_AUDIO_BASE + static_cast<uint32_t>(std::atoi(mid.c_str() + 5));
  else
  {
    pid = 1200;
    for (const auto& kv : m_midPid)
      pid = std::max(pid, kv.second + 1);
  }
  m_midPid[mid] = pid;
  return pid;
}

// what Kodi's audio stream list consists of (a change of it is a stream change, a changed channel
// count of an unchanged stream is not: the decoder follows that in-band)
std::string WHEPDemuxer::AudioSig() const
{
  std::string sig;
  for (const auto& t : m_aset)
    sig += t.mid + "/" + KodiCodecOfPacket(t.codec) + "/" + t.lang + ";";
  for (const auto& d : m_dataStreams)
    sig += "d" + std::to_string(d.pid) + "/" + std::to_string(static_cast<int>(d.kind)) + "/" +
           d.lang + "/" + std::to_string(d.compositionId) + "." + std::to_string(d.ancillaryId) +
           ";";
  return sig;
}

// A PMT change (or a tune) makes the server restart the audio and re-offer within a few hundred ms:
// the set goes from the fast-start track to the full set. Kodi gets one stream change for that, not
// two.
void WHEPDemuxer::ScheduleAudioChange()
{
  m_changeDue = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
}

// The transport's audio track set: the fast-start track (start event), then the m-lines the answer
// took.
void WHEPDemuxer::OnAudioSet(const std::vector<whep::AudioStream>& set)
{
  {
    std::lock_guard<std::mutex> lk(m_mutex);
    if (!m_accepting)
      return;
    // channel counts the bit stream told already are kept
    std::vector<whep::AudioStream> n = set;
    for (auto& t : n)
      for (const auto& o : m_aset)
        if (o.mid == t.mid && o.codec == t.codec && o.channels > 0)
          t.channels = o.channels;
    m_aset = n;
    const bool changed = AudioSig() != m_audioSig;
    if (m_streamsReady && changed)
    {
      std::string l;
      for (const auto& t : m_aset)
        l += " " + t.mid + "=" + KodiCodecOfPacket(t.codec) + "/" + t.lang;
      Logger::Log(LogLevel::LEVEL_INFO, "whep: audio streams changed:%s", l.c_str());
      RebuildStreams();
      ScheduleAudioChange();
    }
  }
  m_cv.notify_all();
}

namespace
{
const char* CodecLabel(whep::Codec c)
{
  return c == whep::Codec::H265 ? "H265" : (c == whep::Codec::Mpeg2 ? "MPEG2" : "H264");
}

// display aspect of a video keyframe (sample aspect ratio applied), 0: let Kodi derive it
float AspectOf(const whep::EsPacket& v)
{
  if (v.codec == whep::Codec::Unknown || v.height <= 0)
    return 0.0f;
  if (v.sarNum > 0 && v.sarDen > 0)
    return static_cast<float>(static_cast<double>(v.width) * v.sarNum /
                              (static_cast<double>(v.height) * v.sarDen));
  if (v.height >= 720)
    return static_cast<float>(v.width) / static_cast<float>(v.height); // HD: square pixels
  return 0.0f;
}
} // namespace

// FNV-1a of the first SPS NAL (H.264 type 7, H.265 type 33) of a keyframe: the keyframes carry the
// parameter sets in-band, and a changed SPS is a changed stream even when the picture size is the
// same
uint64_t WHEPDemuxer::SpsHash(const whep::EsPacket& p) const
{
  const size_t n = std::min<size_t>(p.data.size(), 1024);
  const bool hevc = p.codec == whep::Codec::H265;
  for (size_t i = 0; i + 4 < n; i++)
  {
    if (p.data[i] != 0 || p.data[i + 1] != 0 || p.data[i + 2] != 1)
      continue;
    const uint8_t t = hevc ? (p.data[i + 3] >> 1) & 0x3f : p.data[i + 3] & 0x1f;
    if (t != (hevc ? 33 : 7))
      continue;
    uint64_t h = 1469598103934665603ULL;
    for (size_t j = i + 3; j < p.data.size(); j++)
    {
      if (j + 2 < p.data.size() && p.data[j] == 0 && p.data[j + 1] == 0 &&
          (p.data[j + 2] == 1 || p.data[j + 2] == 0))
        break; // next start code (or trailing zeros)
      h = (h ^ p.data[j]) * 1099511628211ULL;
    }
    return h ? h : 1;
  }
  return 0;
}

void WHEPDemuxer::BuildStreams(const whep::EsPacket& v, uint64_t spsHash)
{
  struct SigSync
  {
    WHEPDemuxer* d;
    // Kodi gets the complete list with the first stream list / a video change
    ~SigSync() { d->m_signalledSig = d->AudioSig(); }
  } sync{this};
  m_codec = v.codec == whep::Codec::Unknown ? whep::Codec::Unknown : v.codec;
  m_width = v.width;
  m_height = v.height;
  m_aspect = AspectOf(v);
  m_fpsRate = v.fpsNum;
  m_fpsScale = v.fpsDen;
  if (v.codec != whep::Codec::Unknown)
  {
    // what Kodi is told about the video: the next keyframe is compared with it
    m_geomKnown = true;
    m_geomCodec = v.codec;
    m_geomW = v.width;
    m_geomH = v.height;
    m_geomAspect = m_aspect;
    m_geomFpsRate = v.fpsNum;
    m_geomFpsScale = v.fpsDen;
    m_geomSps = spsHash;
  }
  RebuildStreams();
}

void WHEPDemuxer::OnStart(const whep::StartEvent& ev)
{
  Logger::Log(
      LogLevel::LEVEL_DEBUG,
      "whep: %s epoch %u: video %s%s, audio %s (source %s%s) pt %d index %d lang '%s' mid '%s'",
      ev.audioEvent ? "audio switch" : "start", ev.epoch, ev.videoCodec.c_str(),
      ev.videoTranscoded ? " transcoded" : (ev.videoPassthrough ? " passthrough" : ""),
      ev.audioCodec.c_str(), ev.audioSource.c_str(), ev.audioTranscoded ? ", transcoded" : "",
      ev.audioPt, ev.audioIndex, ev.audioLang.c_str(), ev.audioMid.c_str());
  bool applyLang = false;
  int langIndex = -1;
  {
    std::lock_guard<std::mutex> lk(m_mutex);
    if (!m_accepting || (!ev.audioEvent && ev.epoch < m_openEpoch))
      return;
    if (!ev.audioEvent)
    {
      m_noVideoStart = ev.videoCodec.empty();
      m_tracks = ev.audioTracks;
      // subtitle / teletext streams of this start (a later start replaces the list)
      m_dataStreams = ev.dataStreams;
      if (m_streamsReady && AudioSig() != m_audioSig)
      {
        RebuildStreams();
        ScheduleAudioChange();
      }
      m_subTimeshift = ev.timeshift;
      m_langApplied = false;
      m_audioIndex = ev.audioIndex;
    }
    m_firstAudioLogged = false;
    // Without the renegotiation the server sends one track at a time: the preferred audio language
    // (setting) is asked for once per start. (With it, the answer chooses.)
    const std::string pref = m_settings->WhepAudioLang();
    const std::shared_ptr<whep::WHEPTransport> tr = Tr();
    if (!ev.audioEvent && !pref.empty() && !m_langApplied && tr && !tr->RenegotiationActive())
    {
      m_langApplied = true;
      bool have = false;
      for (const auto& t : m_tracks)
        if (t.index == ev.audioIndex && t.lang == pref)
          have = true;
      if (!have)
        for (const auto& t : m_tracks)
          if (t.lang == pref)
          {
            langIndex = t.index;
            applyLang = true;
            break;
          }
    }
  }
  m_cv.notify_all();
  if (applyLang)
    // the supervisor does it: this runs on the control channel's callback
    m_pendingLang = langIndex;
}

bool WHEPDemuxer::SelectAudioTrack(int index)
{
  const std::shared_ptr<whep::WHEPTransport> tr = Tr();
  if (!tr || !tr->IsOpen())
    return false;
  CtlGuard guard(*this);
  std::string err;
  bool ok = tr->SetAudioTrack(index, err);
  Logger::Log(ok ? LogLevel::LEVEL_INFO : LogLevel::LEVEL_WARNING, "whep: audio track %d: %s",
              index, ok ? "selected" : err.c_str());
  return ok;
}

void WHEPDemuxer::OnStop(const std::string& reason)
{
  Logger::Log(LogLevel::LEVEL_INFO, "whep: stream stopped by the server: %s", reason.c_str());
  if (reason == "connection lost")
  {
    m_failed = true;
    m_cv.notify_all();
  }
}

void WHEPDemuxer::Push(DEMUX_PACKET* pkt)
{
  m_bufBytes += static_cast<size_t>(pkt->iSize);
  m_buf.push_back(pkt);
  if (m_bufBytes > MAX_BUFFER_BYTES)
  {
    Logger::Log(LogLevel::LEVEL_WARNING, "whep: demux buffer full, discarding %zu packets",
                m_buf.size());
    ClearBuffer();
    // a discontinuity: video resumes at the next keyframe, audio is held back until that picture
    // (the same gate as after a seek), and Kodi is told (like the HTSP demuxer after its overflow)
    // so that it resets its decoders / clock; a stream change which was queued is gone with the
    // buffer
    m_dropVideoUntilKey = true;
    m_videoStartPending = true;
    PushStreamChange();
  }
  m_cv.notify_all();
}

void WHEPDemuxer::PushStreamChange()
{
  DEMUX_PACKET* sc = m_pkt.AllocateDemuxPacket(0);
  if (sc)
  {
    sc->iStreamId = DEMUX_SPECIALID_STREAMCHANGE;
    m_buf.push_back(sc);
  }
}

// A unit of the MP2T track (m_mutex held): DVB subtitle segments / teletext data field / AIT
// section, in the packet layout HTSPDemuxer gives Kodi for DVBSUB / TELETEXT / HBBTV, on the stream
// time of the video and audio.
void WHEPDemuxer::OnData(whep::EsPacket&& p)
{
  if (!m_streamsReady || m_dropVideoUntilKey)
    return;
  if (!m_audioOnly && m_videoStartPending)
    return;
  const uint32_t pid = PID_DATA_BASE + static_cast<uint32_t>(p.pid);
  bool known = false;
  for (const auto& s : m_streams)
    if (s.GetPID() == pid)
      known = true;
  if (!known)
    return; // no Kodi stream (the AIT: Kodi has no HbbTV codec)
  DEMUX_PACKET* pkt = m_pkt.AllocateDemuxPacket(static_cast<int>(p.data.size()));
  if (!pkt)
    return;
  std::memcpy(pkt->pData, p.data.data(), p.data.size());
  pkt->iSize = static_cast<int>(p.data.size());
  pkt->iStreamId = pid;
  pkt->dts = TicksToDvd(p.dts);
  pkt->pts = TicksToDvd(p.pts);
  Push(pkt);
}

void WHEPDemuxer::OnPacket(whep::EsPacket&& p)
{
  std::lock_guard<std::mutex> lk(m_mutex);
  if (!m_accepting || p.epoch < m_openEpoch)
    return;
  if (p.stream == whep::StreamType::Subtitle || p.stream == whep::StreamType::Teletext ||
      p.stream == whep::StreamType::Ait)
  {
    OnData(std::move(p));
    return;
  }
  const bool video = p.stream == whep::StreamType::Video;

  if (!video && !m_streamsReady && m_noVideoStart)
  {
    // radio / audio only channel
    whep::EsPacket none;
    BuildStreams(none);
    m_audioOnly = true;
    m_epoch = p.epoch;
    m_streamsReady = true;
  }
  if (video && p.keyframe)
  {
    bool changed = false;
    const int64_t start = p.pts != whep::NOPTS ? p.pts : p.dts;
    if (m_videoStartPending)
    {
      // first picture after a seek: the stream time jumped, the audio gate starts anew
      m_videoStart = start;
      m_videoStartPending = false;
    }
    const uint64_t sh = SpsHash(p);
    // Does the picture differ from what Kodi was told? Kodi's demuxer client keeps the stream
    // object (and its size / aspect / frame rate / extradata) while the codec stays the same, so a
    // changed video needs another stream id: the video alternates between two.
    const float asp = AspectOf(p);
    const bool differs =
        m_geomKnown &&
        (p.width != m_geomW || p.height != m_geomH || p.codec != m_geomCodec ||
         (p.sarNum > 0 && p.sarDen > 0 && p.height > 0 && std::abs(asp - m_geomAspect) > 0.005f) ||
         (p.fpsNum > 0 && p.fpsDen > 0 &&
          (p.fpsNum != m_geomFpsRate || p.fpsDen != m_geomFpsScale)) ||
         (sh != 0 && m_geomSps != 0 && sh != m_geomSps));
    if (!m_streamsReady)
    {
      if (differs)
      {
        // a new session of the same Kodi stream (reconnect) with another picture
        m_videoPid = m_videoPid == PID_VIDEO ? PID_VIDEO + 1 : PID_VIDEO;
        changed = false; // the stream change comes with the new session (m_pendingStreamChange)
        Logger::Log(LogLevel::LEVEL_INFO,
                    "whep: the picture changed (%dx%d -> %dx%d): video stream id %u", m_geomW,
                    m_geomH, p.width, p.height, m_videoPid);
      }
      BuildStreams(p, sh);
      m_epoch = p.epoch;
      m_streamsReady = true;
      m_videoStart = start;
    }
    else if (differs)
    {
      m_videoPid = m_videoPid == PID_VIDEO ? PID_VIDEO + 1 : PID_VIDEO;
      Logger::Log(LogLevel::LEVEL_INFO,
                  "whep: the picture changed (%dx%d -> %dx%d): video stream id %u", m_geomW,
                  m_geomH, p.width, p.height, m_videoPid);
      // properties differ: rebuild them completely (codec, size, aspect, no stale fields)
      BuildStreams(p, sh);
      m_epoch = p.epoch;
      m_videoStart = start;
      changed = true;
    }
    else if (p.epoch != m_epoch)
    {
      // new epoch with identical properties: no stream change (avoids a decoder re-init); the new
      // SPS/PPS arrive in-band with the keyframe. Only the timeline start is renewed.
      Logger::Log(LogLevel::LEVEL_DEBUG,
                  "whep: epoch %u -> %u, stream properties unchanged (%s %dx%d)", m_epoch, p.epoch,
                  CodecLabel(p.codec), p.width, p.height);
      m_epoch = p.epoch;
      m_videoStart = start;
    }
    m_dropVideoUntilKey = false;
    if (changed)
    {
      Logger::Log(LogLevel::LEVEL_DEBUG, "whep: stream change (epoch %u, %s %dx%d aspect %.3f)",
                  p.epoch, CodecLabel(p.codec), p.width, p.height, m_aspect);
      PushStreamChange();
    }
  }
  if (!m_streamsReady)
    return;
  if (video && m_dropVideoUntilKey)
    return;
  uint32_t pid = m_videoPid;
  if (!video)
  {
    // the server's audio can run ahead of the video by ~100 ms (video needs the keyframe): do not
    // hand Kodi audio from before the first picture, that only makes it wait / drop with a skewed
    // clock.
    if (!m_audioOnly &&
        (m_videoStartPending || (m_videoStart != whep::NOPTS && p.dts < m_videoStart)))
      return;
    // The track (m-line) of the packet. A track the transport did not announce (no start event yet,
    // a server without renegotiation) is added from the packet.
    const std::string mid = p.mid.empty() ? "audio" : p.mid;
    const std::string pc = KodiCodecOfPacket(p.codec);
    whep::AudioStream* st = nullptr;
    for (auto& t : m_aset)
      if (t.mid == mid)
        st = &t;
    if (!st)
    {
      const std::shared_ptr<whep::WHEPTransport> tr = Tr();
      if (pc.empty() || (tr && tr->RenegotiationActive() && !m_aset.empty()))
        return; // not a track we took
      whep::AudioStream n;
      n.mid = mid;
      n.codec = p.codec == whep::Codec::Latm ? whep::Codec::Aac : p.codec;
      n.channels = p.channels;
      n.sampleRate = p.sampleRate;
      m_aset.push_back(n);
      st = &m_aset.back();
      Logger::Log(LogLevel::LEVEL_INFO, "whep: audio track %s (%s, %d ch) added from the stream",
                  mid.c_str(), pc.c_str(), p.channels);
      RebuildStreams();
      ScheduleAudioChange();
    }
    else if (!pc.empty() && pc != KodiCodecOfPacket(st->codec))
    {
      // the format of the track is another one than announced: new stream properties
      Logger::Log(LogLevel::LEVEL_INFO, "whep: audio %s codec %s -> %s (%d ch, %d Hz)", mid.c_str(),
                  KodiCodecOfPacket(st->codec).c_str(), pc.c_str(), p.channels, p.sampleRate);
      st->codec = p.codec == whep::Codec::Latm ? whep::Codec::Aac : p.codec;
      if (p.channels > 0)
        st->channels = p.channels;
      if (p.sampleRate > 0)
        st->sampleRate = p.sampleRate;
      RebuildStreams();
      ScheduleAudioChange();
    }
    else if ((p.channels > 0 && p.channels != st->channels) ||
             (p.sampleRate > 0 && p.sampleRate != st->sampleRate))
    {
      // in-band change of the channel layout (e.g. AC-3 2.0 <-> 5.1): the decoder follows it, Kodi
      // is not told (no stream change), the list is only brought up to date
      st->channels = p.channels > 0 ? p.channels : st->channels;
      st->sampleRate = p.sampleRate > 0 ? p.sampleRate : st->sampleRate;
      RebuildStreams();
    }
    pid = PidOfMid(mid);
  }
  bool& logged = video ? m_firstVideoLogged : m_firstAudioLogged;
  if (!logged)
  {
    logged = true;
    Logger::Log(
        LogLevel::LEVEL_INFO, "whep: first %s packet to Kodi: dts %.0f ms pts %.0f ms (%s%s)",
        video ? "video" : "audio", p.dts / 90.0, (p.pts == whep::NOPTS ? p.dts : p.pts) / 90.0,
        video ? (CodecLabel(p.codec)) : KodiCodecOfPacket(p.codec).c_str(),
        video ? "" : (" " + std::to_string(p.channels) + "ch").c_str());
  }

  DEMUX_PACKET* pkt = m_pkt.AllocateDemuxPacket(static_cast<int>(p.data.size()));
  if (!pkt)
    return;
  std::memcpy(pkt->pData, p.data.data(), p.data.size());
  pkt->iSize = static_cast<int>(p.data.size());
  pkt->iStreamId = pid;
  pkt->dts = TicksToDvd(p.dts);
  // video: pts = dts + the server's pts-offset extension (B frames), audio: pts = dts
  pkt->pts = p.pts == whep::NOPTS ? STREAM_NOPTS_VALUE : TicksToDvd(p.pts);
  Push(pkt);
}

// ---------------------------------------------------------------- timeshift
//
// What Kodi expects (VideoPlayer / InputStreamPVRBase, the same as from the HTSP demuxer):
// - packet dts/pts, the seek start pts and the PTSBegin/PTSEnd of GetStreamTimes are one time
//   domain (the server's stream time, like the position of the HTSP timeshift status), PTSStart
//   is 0; a seek jumps in that domain, a pause does not.
// - SeekTime(ms) is in that domain (displayed time + PTSStart); the addon returns the start pts the
//   stream continues at; Kodi flushes its queues but not the demuxer: the addon has to drop what it
//   buffered (the HTSP demuxer does it on the subscriptionSkip).
// - SetSpeed(x) with x != 0 is "play": Kodi does fast forward / rewind itself with seeks.
// - IsRealTimeStream: the stream is delivered at real time rate (no faster than it plays).

bool WHEPDemuxer::CanTimeshift()
{
  const std::shared_ptr<whep::WHEPTransport> tr = Tr();
  const bool can = m_active && tr && tr->IsOpen() && !m_failed && tr->ServerHasTimeshift();
  if (can != m_loggedCan)
  {
    m_loggedCan = can;
    Logger::Log(LogLevel::LEVEL_INFO, "whep: kodi asks CanPauseStream/CanSeekStream: %s",
                can ? "yes" : "no");
  }
  return can;
}

// The subscription needs a timeshift buffer for pause / seek. The server gives a prepared
// subscription its on-demand timeshift chain already (the start event of the activated subscription
// says "timeshift"), and a cold tune has it as well: then there is nothing to do, no new
// subscription, no gap. Only a subscription the server reports without timeshift is tuned again
// with one (the picture restarts at live: a gap of the tune round trip plus the wait for the next
// keyframe).
bool WHEPDemuxer::EnsureTimeshift(const std::shared_ptr<whep::WHEPTransport>& tr)
{
  if (!tr || !tr->IsOpen())
    return false;
  if (tr->GetTimeshift().available)
    return true;
  if (!tr->ServerHasTimeshift())
    return false;
  Logger::Log(LogLevel::LEVEL_INFO,
              "whep: the subscription has no timeshift buffer, tuning channel %s again with one",
              m_channel.c_str());
  const auto t0 = std::chrono::steady_clock::now();
  std::string err;
  bool prep = false, same = false;
  if (!tr->Tune(m_channel, StreamProfile(), err, 3000, &prep, true, &same))
  {
    Logger::Log(LogLevel::LEVEL_WARNING, "whep: timeshift tune failed: %s", err.c_str());
    return false;
  }
  if (!same)
  {
    // a new subscription: media of the old one is ignored, the first picture of the new one
    // restarts the audio gate (the server keeps the running one when it has the timeshift already:
    // same epoch, no start, nothing to wait for)
    std::lock_guard<std::mutex> lk(m_mutex);
    m_openEpoch = tr->Epoch();
    m_accepting = true;
    m_videoStartPending = true;
  }
  // the buffer is usable with the first picture of the new subscription
  for (int i = 0; i < 40 && !m_aborted && !m_supStop; i++)
  {
    if (tr->GetTimeshift().valid)
      break;
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  Logger::Log(LogLevel::LEVEL_INFO,
              "whep: timeshift subscription ready after %lld ms (available %d valid %d)",
              static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::steady_clock::now() - t0)
                                         .count()),
              tr->GetTimeshift().available, tr->GetTimeshift().valid);
  return tr->GetTimeshift().available;
}

void WHEPDemuxer::SetSpeed(int speed)
{
  Logger::Log(LogLevel::LEVEL_INFO, "whep: kodi SetSpeed(%d)", speed);
  if (!CanTimeshift() || m_reconnecting)
    return; // (a session being re-established has not told its timeshift state yet)
  const std::shared_ptr<whep::WHEPTransport> tr = Tr();
  if (!tr)
    return;
  CtlGuard guard(*this);
  whep::TimeshiftInfo ti = tr->GetTimeshift();
  // like the HTSP demuxer: pause or play; fast forward / rewind are Kodi's own seeks at normal
  // speed
  const int percent = speed == 0 ? 0 : 100;
  if (ti.available && ti.speed == percent)
    return;
  if (percent == 100 && !ti.available)
    return; // nothing to resume
  if (!EnsureTimeshift(tr))
    return;
  {
    std::lock_guard<std::mutex> al(m_anchorMutex);
    m_speedChangeAt = std::chrono::steady_clock::now();
  }
  std::string err;
  bool ok = percent == 0 ? tr->Pause(err) : tr->SetSpeed(percent, err);
  Logger::Log(ok ? LogLevel::LEVEL_INFO : LogLevel::LEVEL_WARNING, "whep: speed %d%%: %s", percent,
              ok ? "ok" : err.c_str());
}

void WHEPDemuxer::PauseStream(bool paused)
{
  Logger::Log(LogLevel::LEVEL_INFO, "whep: kodi PauseStream(%s)", paused ? "true" : "false");
  SetSpeed(paused ? 0 : 1000);
}

bool WHEPDemuxer::SeekTime(double timeMs, bool backwards, double& startPts)
{
  if (m_reconnecting)
    return false;
  const std::shared_ptr<whep::WHEPTransport> tr = Tr();
  if (!tr)
    return false;
  CtlGuard guard(*this);
  const whep::TimeshiftInfo before = tr->GetTimeshift();
  Logger::Log(
      LogLevel::LEVEL_INFO,
      "whep: kodi SeekTime(%.0f ms, backwards %d) (buffer %.1f..%.1f s, position %.1f s, valid %d)",
      timeMs, backwards ? 1 : 0, before.beginTicks / 90000.0, before.endTicks / 90000.0,
      before.posTicks / 90000.0, before.valid ? 1 : 0);
  if (!CanTimeshift() || !EnsureTimeshift(tr))
    return false;
  {
    // Kodi flushes its own queues but not this buffer: what was read ahead belongs to the old
    // position. This is done before the request: the media of the new position (and its timeline
    // event) can arrive before the reply does, and its first keyframe must not be thrown away with
    // the old buffer. Until that keyframe the video is dropped and the audio held back (the gate of
    // m_videoStartPending).
    std::lock_guard<std::mutex> lk(m_mutex);
    ClearBuffer();
    m_videoStartPending = true;
    m_dropVideoUntilKey = true;
    m_firstVideoLogged = m_firstAudioLogged = false;
  }
  int64_t landed = 0;
  std::string err;
  if (!tr->SeekTicks(static_cast<int64_t>(timeMs * 90.0), landed, err))
  {
    // like the HTSP demuxer: the buffer is flushed anyway, the stream resumes at the next keyframe
    Logger::Log(LogLevel::LEVEL_WARNING, "whep: seek to %.0f ms failed: %s", timeMs, err.c_str());
    return false;
  }
  startPts = TicksToDvd(landed);
  Logger::Log(LogLevel::LEVEL_INFO, "whep: seek to %.0f ms -> start pts %.0f ms", timeMs,
              startPts / 1000.0);
  return true;
}

int64_t WHEPDemuxer::TimeshiftBehindLiveMs()
{
  const std::shared_ptr<whep::WHEPTransport> tr = Tr();
  if (!m_active || !tr || m_reconnecting || m_failed)
    return 0;
  const whep::TimeshiftInfo ti = tr->GetTimeshift();
  if (!ti.available || !ti.valid)
    return 0;
  return std::max<int64_t>(0, (ti.endTicks - ti.beginTicks) / 90);
}

bool WHEPDemuxer::SeekToWallTime(int64_t utc)
{
  const std::shared_ptr<whep::WHEPTransport> tr = Tr();
  if (!tr || !CanTimeshift())
    return false;
  const whep::TimeshiftInfo ti = tr->GetTimeshift();
  if (!ti.available || !ti.valid)
    return false;
  const int64_t behindMs = std::max<int64_t>(0, (std::time(nullptr) - utc) * 1000);
  // the live edge is the end of the buffer; the programme start lies behind it
  int64_t target = ti.endTicks / 90 - behindMs;
  target = std::max<int64_t>(target, ti.beginTicks / 90 + 500);
  double startPts = 0;
  if (!SeekTime(static_cast<double>(target), true, startPts))
    return false;
  std::lock_guard<std::mutex> lk(m_mutex);
  PushStreamChange(); // Kodi restarts its decoders / clock at the new position
  m_cv.notify_all();
  Logger::Log(LogLevel::LEVEL_INFO, "whep: epg catch-up: %lld s behind live",
              static_cast<long long>(behindMs / 1000));
  return true;
}

// Kodi: the wall clock time of PTSStart + (position - PTSStart) is the time of day of the position.
// The wall clock time of stream time 0 is "now minus the stream time of the live edge" (the end of
// the buffer). The end only moves while the stream plays at normal speed, and it is known to a
// second or so: the value is smoothed, and latched while paused / just after a speed change, so
// that the time of day on the OSD neither jitters nor runs away during a pause.
PVR_ERROR WHEPDemuxer::GetStreamTimes(kodi::addon::PVRStreamTimes& times)
{
  const std::shared_ptr<whep::WHEPTransport> tr = Tr();
  if (!m_active || !tr || m_reconnecting || m_failed)
    return PVR_ERROR_NOT_IMPLEMENTED; // after a reconnect the buffer is the new session's: live
  whep::TimeshiftInfo ti = tr->GetTimeshift();
  if (!ti.available || !ti.valid)
    return PVR_ERROR_NOT_IMPLEMENTED;
  const auto steadyNow = std::chrono::steady_clock::now();
  const double wall =
      std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
  const double cand = wall - ti.endTicks / 90000.0;
  time_t startTime;
  {
    std::lock_guard<std::mutex> al(m_anchorMutex);
    const uint32_t epoch = tr->Epoch();
    if (!m_anchorValid || m_anchorEpoch != epoch || std::abs(cand - m_anchor) > 5.0)
    {
      m_anchor = cand;
      m_anchorEpoch = epoch;
      m_anchorValid = true;
    }
    else if (ti.speed == 100 && steadyNow - m_speedChangeAt > std::chrono::seconds(3))
      m_anchor += 0.1 * (cand - m_anchor);
    startTime = static_cast<time_t>(std::llround(m_anchor));
  }
  times.SetStartTime(startTime);
  times.SetPTSStart(0);
  times.SetPTSBegin(static_cast<int64_t>(TicksToDvd(ti.beginTicks)));
  times.SetPTSEnd(static_cast<int64_t>(TicksToDvd(ti.endTicks)));
  if (steadyNow - m_lastTimesLog > std::chrono::seconds(5))
  {
    m_lastTimesLog = steadyNow;
    Logger::Log(LogLevel::LEVEL_INFO,
                "whep: kodi GetStreamTimes: buffer %.1f..%.1f s, position %.1f s (%.1f s behind "
                "live), speed %d%%",
                ti.beginTicks / 90000.0, ti.endTicks / 90000.0, ti.posTicks / 90000.0,
                (ti.endTicks - ti.posTicks) / 90000.0, ti.speed);
  }
  return PVR_ERROR_NO_ERROR;
}

bool WHEPDemuxer::IsTimeshifting()
{
  const std::shared_ptr<whep::WHEPTransport> tr = Tr();
  bool r = false;
  if (m_active && tr && !m_reconnecting && !m_failed)
  {
    whep::TimeshiftInfo ti = tr->GetTimeshift();
    r = ti.available && ti.valid && (ti.speed != 100 || ti.shiftMs > 1000);
  }
  if (static_cast<int>(r) != m_loggedTimeshifting)
  {
    m_loggedTimeshifting = r;
    Logger::Log(LogLevel::LEVEL_INFO, "whep: kodi IsTimeshifting: %s", r ? "yes" : "no");
  }
  return r;
}

// The WHEP stream is always delivered at the rate it plays (the server paces it, a buffered
// position is played out at 1x too), unlike the HTSP timeshift which the addon can ask to fill
// faster (FillBuffer). For Kodi "not real time" means the demuxer can run ahead: its queues are
// expected to be full, an empty audio queue then makes it flush and re-seek ("seeked to <buffer
// start>" after a pause); real time streams are buffered / speed adjusted instead.
bool WHEPDemuxer::IsRealTimeStream()
{
  if (m_loggedRealTime != 1)
  {
    m_loggedRealTime = 1;
    Logger::Log(LogLevel::LEVEL_INFO,
                "whep: kodi IsRealTimeStream: yes (always, the server paces the stream)");
  }
  return true;
}

DEMUX_PACKET* WHEPDemuxer::Read()
{
  // Never blocks for long and never returns nullptr (that would end playback): while the session is
  // being re-established (m_reconnecting, see the supervisor) Kodi gets empty packets and keeps its
  // player alive.
  std::unique_lock<std::mutex> lk(m_mutex);
  if (m_buf.empty() && !m_aborted && !(m_pendingStreamChange && m_streamsReady))
    m_cv.wait_for(
        lk, std::chrono::milliseconds(100), [this]
        { return !m_buf.empty() || m_aborted || (m_pendingStreamChange && m_streamsReady); });
  if (m_pendingStreamChange && m_streamsReady && !m_aborted)
  {
    // new session: Kodi re-reads the stream list (CurrentStreams) and restarts its decoders / A/V
    // clock
    m_pendingStreamChange = false;
    m_signalledSig = AudioSig();
    DEMUX_PACKET* sc = m_pkt.AllocateDemuxPacket(0);
    if (sc)
    {
      sc->iStreamId = DEMUX_SPECIALID_STREAMCHANGE;
      return sc;
    }
  }
  if (m_streamsReady && !m_aborted && AudioSig() != m_signalledSig &&
      std::chrono::steady_clock::now() >= m_changeDue)
  {
    Logger::Log(LogLevel::LEVEL_DEBUG, "whep: audio streams changed: stream change to Kodi");
    m_signalledSig = AudioSig();
    DEMUX_PACKET* sc = m_pkt.AllocateDemuxPacket(0);
    if (sc)
    {
      sc->iStreamId = DEMUX_SPECIALID_STREAMCHANGE;
      return sc;
    }
  }
  if (!m_buf.empty())
  {
    DEMUX_PACKET* p = m_buf.front();
    m_buf.pop_front();
    m_bufBytes -= static_cast<size_t>(p->iSize);
    return p;
  }
  lk.unlock();
  return m_pkt.AllocateDemuxPacket(0);
}
