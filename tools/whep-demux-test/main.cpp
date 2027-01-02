// whep-demux-test: runs the addon's WHEPDemuxer against a tvheadend without Kodi. A thread plays
// Kodi's demux thread (calls Read() in a loop, handles stream changes) and reports what Kodi would
// see:
// gaps of the picture, time to the first picture after an outage, the longest time Read() blocked,
// nullptr returns (which would end playback in Kodi).
// extra modes: --seeks S (seek every S s, checks the first video packet after each is a keyframe
// and audio follows),
// --storm S (pause / resume / seek at random every ~S s from a second thread, like Kodi's player
//   thread),
// --times (prints GetStreamTimes' start time each second), --zap CH --zap-at S (Close + Open CH),
// --idle-cycle N --idle-secs K (Close, wait K s +- jitter, Open, with an ExpireIdle(K) thread: zap
//   at the idle boundary),
// --abort-open MS (Open on a thread, Abort after MS, reports the time to return) --abort-close
//   (Abort, Close timing)
// usage: whep-demux-test <host> <http-port> <channel> <seconds> [--pause-at S --resume-at S]
//   [--prepare CH]
#include "InstanceSettings.h"
#include "WHEPDemuxer.h"
#include "utilities/Logger.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <unistd.h>

// kodi::Log (header-only) is linked but never called here
namespace kodi
{
namespace addon
{
AddonGlobalInterface* CPrivateBase::m_interface = nullptr;
}
} // namespace kodi

using namespace tvheadend;
using namespace tvheadend::utilities;

static double Now()
{
  using namespace std::chrono;
  // wall clock (seconds modulo 1000) so that the log lines can be compared with the test script's
  return duration<double>(system_clock::now().time_since_epoch()).count() -
         1000.0 * (long)(duration<double>(system_clock::now().time_since_epoch()).count() / 1000.0);
}

static bool g_curlHttp = false;
// --hbbtv: pretend Kodi knew an HBBTV codec (it does not), to see the AIT sections
static bool g_hbbtv = false;

struct Handler : IHTSPDemuxPacketHandler
{
  kodi::addon::PVRCodec GetCodecByName(const std::string& n) const override
  {
    kodi::addon::PVRCodec c;
    // the names Kodi's CCodecIds resolves (FFmpeg decoders, TELETEXT); HBBTV is unknown to Kodi
    if (n == "HBBTV" && g_hbbtv)
    {
      c.SetCodecType(PVR_CODEC_TYPE_SUBTITLE);
      c.SetCodecId(1);
      return c;
    }
    if (n == "HBBTV")
      return c; // PVR_CODEC_TYPE_UNKNOWN
    c.SetCodecType(n == "H264" || n == "HEVC" || n == "MPEG2VIDEO" ? PVR_CODEC_TYPE_VIDEO
                   : n == "DVBSUB" || n == "TELETEXT"              ? PVR_CODEC_TYPE_SUBTITLE
                                                                   : PVR_CODEC_TYPE_AUDIO);
    c.SetCodecId(n == "H264"         ? 27
                 : n == "HEVC"       ? 173
                 : n == "MPEG2VIDEO" ? 2
                 : n == "DVBSUB"     ? 94209
                 : n == "TELETEXT"   ? 94213
                                     : 86017);
    return c;
  }
  DEMUX_PACKET* AllocateDemuxPacket(int size) override
  {
    DEMUX_PACKET* p = static_cast<DEMUX_PACKET*>(calloc(1, sizeof(DEMUX_PACKET)));
    p->pData = static_cast<uint8_t*>(calloc(1, size > 0 ? size : 1));
    p->iSize = size;
    p->iStreamId = -1;
    return p;
  }
  void FreeDemuxPacket(DEMUX_PACKET* p) override
  {
    if (!p)
      return;
    free(p->pData);
    free(p);
  }
};

// does the access unit contain an IDR slice (H.264 NAL 5) or an SPS (7)?
static bool IsKey(const DEMUX_PACKET* p)
{
  for (int i = 0; i + 3 < p->iSize && i < 2048; i++)
    if (p->pData[i] == 0 && p->pData[i + 1] == 0 && p->pData[i + 2] == 1)
    {
      int t = p->pData[i + 3] & 0x1f;
      if (t == 5 || t == 7)
        return true;
    }
  return false;
}

static bool IsVideoPid(int id)
{
  return id >= 1000 && id < 1100;
}

// stands in for Kodi's VFS (libcurl): runs curl, which answers the Digest challenge of the URL's
// credentials
static bool CurlHttp(const tvheadend::whep::HttpRequest& rq,
                     tvheadend::whep::HttpResponse& rs,
                     std::string& error)
{
  char tmpl[] = "/tmp/whepcurlXXXXXX";
  int fd = mkstemp(tmpl);
  if (fd < 0)
  {
    error = "mkstemp";
    return false;
  }
  close(fd);
  std::string in = std::string(tmpl) + ".in", hd = std::string(tmpl) + ".hd",
              bd = std::string(tmpl) + ".bd";
  FILE* f = fopen(in.c_str(), "wb");
  fwrite(rq.body.data(), 1, rq.body.size(), f);
  fclose(f);
  std::string cmd = "curl -sk --anyauth -X " + rq.method + " --max-time 10 -D " + hd + " -o " + bd;
  if (!rq.body.empty())
    cmd += " --data-binary @" + in;
  if (!rq.contentType.empty())
    cmd += " -H 'Content-Type: " + rq.contentType + "'";
  for (auto& h : rq.headers)
    cmd += " -H '" + h.first + ": " + h.second + "'";
  cmd += " '" + rq.url + "'";
  fprintf(stderr, "[curl-http] %s %s\n", rq.method.c_str(),
          rq.url.substr(0, rq.url.find('@') == std::string::npos ? 30 : rq.url.find('@')).c_str());
  int rc = system(cmd.c_str());
  std::string hdrs;
  {
    FILE* h = fopen(hd.c_str(), "rb");
    char b[4096];
    size_t n;
    while (h && (n = fread(b, 1, sizeof(b), h)) > 0)
      hdrs.append(b, n);
    if (h)
      fclose(h);
  }
  {
    FILE* h = fopen(bd.c_str(), "rb");
    char b[4096];
    size_t n;
    while (h && (n = fread(b, 1, sizeof(b), h)) > 0)
      rs.body.append(b, n);
    if (h)
      fclose(h);
  }
  remove(in.c_str());
  remove(hd.c_str());
  remove(bd.c_str());
  remove(tmpl);
  if (rc != 0 || hdrs.empty())
  {
    error = "curl failed";
    return false;
  }
  // the last status line / header block (after 401 / 100 blocks)
  size_t p = hdrs.rfind("HTTP/");
  std::string blk = hdrs.substr(p);
  rs.status = atoi(blk.c_str() + blk.find(' ') + 1);
  size_t pos = blk.find('\n');
  while (pos != std::string::npos && pos + 1 < blk.size())
  {
    size_t e = blk.find('\n', pos + 1);
    std::string line =
        blk.substr(pos + 1, e == std::string::npos ? std::string::npos : e - pos - 1);
    while (!line.empty() && (line.back() == '\r'))
      line.pop_back();
    size_t c = line.find(':');
    if (c != std::string::npos)
    {
      std::string k = line.substr(0, c), v = line.substr(c + 1);
      while (!v.empty() && v[0] == ' ')
        v.erase(0, 1);
      for (auto& ch : k)
        ch = (char)tolower(ch);
      rs.headers[k] = v;
    }
    pos = e;
  }
  return true;
}

int main(int argc, char** argv)
{
  if (argc < 5)
  {
    fprintf(stderr,
            "usage: %s host http-port channel seconds [--pause-at S --resume-at S] [--prepare CH] "
            "[--user U --pass P] [--seeks S] [--storm S] [--times] [--zap CH --zap-at S] "
            "[--idle-cycle N --idle-secs K] [--abort-open MS] [--abort-close]\n",
            argv[0]);
    return 2;
  }
  auto st = std::make_shared<InstanceSettings>();
  st->host = argv[1];
  st->port = atoi(argv[2]);
  std::string channel = argv[3];
  double seconds = atof(argv[4]);
  double pauseAt = -1, resumeAt = -1, seekEvery = -1, storm = -1, zapAt = -1;
  int idleCycle = 0, idleSecs = 2, abortOpenMs = -1;
  bool times = false, abortClose = false, zapDirect = false;
  std::string zapCh;
  std::vector<std::string> prep;
  bool signalInfo = false;
  double catchupAt = -1;
  long catchupBack = 6;
  bool caughtUp = false;
  // --dump-video FILE (elementary stream of the video pids), --dump-data PREFIX (subtitle /
  // teletext packets)
  std::string dumpVideo, dumpData;
  FILE* dv = nullptr;
  std::map<int, FILE*> ddata, didx;
  long dataPk[2] = {0, 0};
  std::map<int, long> dataCount;
  FILE* ptsLog = nullptr;
  double retuneAt = -1;
  bool retuned = false;
  double lastSigPrint = 0;
  for (int i = 5; i < argc; i++)
  {
    std::string a = argv[i];
    if (a == "--pause-at" && i + 1 < argc)
      pauseAt = atof(argv[++i]);
    else if (a == "--resume-at" && i + 1 < argc)
      resumeAt = atof(argv[++i]);
    else if (a == "--prepare" && i + 1 < argc)
      prep.push_back(argv[++i]);
    else if (a == "--user" && i + 1 < argc)
      st->user = argv[++i];
    else if (a == "--pass" && i + 1 < argc)
      st->pass = argv[++i];
    else if (a == "--tls")
    {
      st->tls = true;
      st->https = true;
    }
    else if (a == "--ca-file" && i + 1 < argc)
      st->tlsPem = argv[++i];
    else if (a == "--no-tls-verify")
      st->tlsVerify = false;
    else if (a == "--seeks" && i + 1 < argc)
      seekEvery = atof(argv[++i]);
    else if (a == "--storm" && i + 1 < argc)
      storm = atof(argv[++i]);
    else if (a == "--times")
      times = true;
    else if (a == "--zap-direct")
      zapDirect = true;
    else if (a == "--zap" && i + 1 < argc)
      zapCh = argv[++i];
    else if (a == "--zap-at" && i + 1 < argc)
      zapAt = atof(argv[++i]);
    else if (a == "--idle-cycle" && i + 1 < argc)
      idleCycle = atoi(argv[++i]);
    else if (a == "--idle-secs" && i + 1 < argc)
      idleSecs = atoi(argv[++i]);
    else if (a == "--abort-open" && i + 1 < argc)
      abortOpenMs = atoi(argv[++i]);
    else if (a == "--abort-close")
      abortClose = true;
    else if (a == "--profile" && i + 1 < argc)
      st->profile = argv[++i];
    else if (a == "--signal")
      signalInfo = true;
    else if (a == "--hbbtv")
      g_hbbtv = true;
    else if (a == "--catchup-at" && i + 1 < argc)
      catchupAt = atof(argv[++i]);
    else if (a == "--catchup-back" && i + 1 < argc)
      catchupBack = atol(argv[++i]);
    else if (a == "--https")
      st->https = true;
    else if (a == "--curl-http")
      // https via a hook (curl): the path Kodi's VFS takes in the addon
      g_curlHttp = true;
    else if (a == "--dump-video" && i + 1 < argc)
      dumpVideo = argv[++i];
    else if (a == "--dump-data" && i + 1 < argc)
      dumpData = argv[++i];
    else if (a == "--pts-log" && i + 1 < argc)
      ptsLog = fopen(argv[++i], "w");
    else if (a == "--retune-at" && i + 1 < argc)
      retuneAt = atof(argv[++i]);
  }
  Logger::GetInstance().SetImplementation(
      [](LogLevel l, const char* m)
      {
        if (l == LogLevel::LEVEL_DEBUG || l == LogLevel::LEVEL_TRACE)
          return;
        printf("%9.3f LOG %s\n", Now(), m);
        fflush(stdout);
      });
  Handler h;
  WHEPDemuxer d(st, h, [] { return std::string(); }, [] { return std::string(); });
  if (g_curlHttp)
    d.SetHttpFn(CurlHttp);
  Now();

  if (abortOpenMs >= 0)
  {
    // Open blocks (server stopped / unreachable), Kodi aborts: how fast does Open return, and is it
    // an abort?
    std::thread ab(
        [&]
        {
          std::this_thread::sleep_for(std::chrono::milliseconds(abortOpenMs));
          printf("%9.3f ABORT\n", Now());
          d.Abort();
        });
    double t0 = Now();
    bool ok = d.Open(channel);
    double t1 = Now();
    ab.join();
    printf(
        "%9.3f ABORT-OPEN returned %d after %.2f s, aborted=%d (abort came after %.2f s) -> %s\n",
        Now(), ok, t1 - t0, d.Aborted(), abortOpenMs / 1000.0,
        (!ok && d.Aborted() && t1 - t0 < abortOpenMs / 1000.0 + 0.4) ? "PASS" : "FAIL");
    double c0 = Now();
    d.Close();
    d.Shutdown();
    printf("%9.3f Close+Shutdown took %.2f s\n", Now(), Now() - c0);
    return 0;
  }

  if (!dumpVideo.empty())
    dv = fopen(dumpVideo.c_str(), "wb");
  if (!d.Open(channel))
  {
    printf("%9.3f FAIL open\n", Now());
    return 1;
  }
  if (!prep.empty())
    d.Prepare(prep);
  printf("%9.3f OPEN ok\n", Now());

  std::atomic<bool> stopThreads{false};
  std::atomic<long> seekOk{0}, seekFail{0}, ctlOps{0}, pauseGen{0};
  std::atomic<bool> pausedNow{false};
  std::vector<std::thread> threads;
  std::mt19937 rng(12345);
  // Kodi's player thread: pause / resume / seek at random (storm), or a seek every seekEvery s
  if (storm > 0 || seekEvery > 0)
    threads.emplace_back(
        [&]
        {
          std::mt19937 r(777);
          bool paused = false;
          while (!stopThreads)
          {
            double wait = storm > 0 ? storm * (0.3 + (r() % 1000) / 1000.0 * 1.4) : seekEvery;
            for (int k = 0; k < static_cast<int>(wait * 20) && !stopThreads; k++)
              std::this_thread::sleep_for(std::chrono::milliseconds(50));
            if (stopThreads)
              break;
            int op = storm > 0 ? static_cast<int>(r() % 3) : 2;
            ctlOps++;
            if (op == 0)
            {
              pausedNow = true;
              pauseGen++;
              d.PauseStream(true);
              paused = true;
            }
            else if (op == 1)
            {
              d.PauseStream(false);
              paused = false;
              pausedNow = false;
            }
            else
            {
              if (paused)
              {
                d.PauseStream(false);
                paused = false;
                pausedNow = false;
              }
              double sp = 0;
              std::vector<kodi::addon::PVRStreamProperties> s;
              // position: some seconds back from "now" in the server's stream time domain
              kodi::addon::PVRStreamTimes tt;
              double target = 0;
              if (d.GetStreamTimes(tt) == PVR_ERROR_NO_ERROR)
              {
                target = (tt.GetPTSEnd() - (3 + r() % 8) * 1000000.0) / 1000.0;
                if (target < tt.GetPTSBegin() / 1000.0 + 300)
                  target = tt.GetPTSBegin() / 1000.0 + 300;
              }
              else
                continue; // no buffer yet
              if (d.SeekTime(target, true, sp))
              {
                seekOk++;
                printf("%9.3f SEEK ok target %.1f s\n", Now(), target / 1000.0);
              }
              else
              {
                seekFail++;
                printf("%9.3f SEEK failed (target %.1f s)\n", Now(), target / 1000.0);
              }
            }
          }
        });
  if (times)
    threads.emplace_back(
        [&]
        {
          while (!stopThreads)
          {
            kodi::addon::PVRStreamTimes tt;
            if (d.GetStreamTimes(tt) == PVR_ERROR_NO_ERROR)
              printf("%9.3f TIMES start=%ld ptsend=%.2f ptsbegin=%.2f\n", Now(),
                     (long)tt.GetStartTime(), tt.GetPTSEnd() / 1e6, tt.GetPTSBegin() / 1e6);
            for (int k = 0; k < 20 && !stopThreads; k++)
              std::this_thread::sleep_for(std::chrono::milliseconds(50));
          }
        });
  // the timer thread of CTvheadend::CloseExpiredSubscriptions
  std::atomic<bool> idleMode{idleCycle > 0};
  if (idleCycle > 0)
    threads.emplace_back(
        [&]
        {
          while (!stopThreads)
          {
            d.ExpireIdle(idleSecs);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
          }
        });

  double lastVideo = Now(), maxBlock = 0;
  long video = 0, audio = 0, empty = 0, nulls = 0, sc = 0, nonKeyFirst = 0, seeksChecked = 0,
       audioMute = 0;
  bool paused = false, zapped = false;
  int lastVid = -1;
  const auto startT = std::chrono::steady_clock::now();
  auto rel = [&]
  { return std::chrono::duration<double>(std::chrono::steady_clock::now() - startT).count(); };
  const auto endT = std::chrono::steady_clock::now() +
                    std::chrono::milliseconds(static_cast<long>(seconds * 1000));

  if (idleCycle > 0)
  {
    // zap at the idle boundary: Close, wait idleSecs +- jitter, Open, the picture must come
    int bad = 0;
    for (int n = 0; n < idleCycle; n++)
    {
      d.Close();
      double w = idleSecs + ((int)(rng() % 1200) - 600) / 1000.0;
      std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<long>(w * 1000)));
      bool ok = d.Open(channel);
      long v = 0, e = 0;
      auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
      while (ok && std::chrono::steady_clock::now() < until)
      {
        DEMUX_PACKET* p = d.Read();
        if (!p)
          break;
        if (IsVideoPid(p->iStreamId) && p->iSize > 0)
          v++;
        else if (p->iSize == 0 && p->iStreamId == -1)
          e++;
        h.FreeDemuxPacket(p);
      }
      bool good = ok && v > 10;
      if (!good)
        bad++;
      printf("%9.3f IDLE-CYCLE %d wait %.2f s open=%d video=%ld empty=%ld -> %s\n", Now(), n, w, ok,
             v, e, good ? "ok" : "FAIL (no picture)");
    }
    stopThreads = true;
    for (auto& t : threads)
      t.join();
    printf("%9.3f IDLE-CYCLES %d failed %d\n", Now(), idleCycle, bad);
    d.Close();
    d.Shutdown();
    return bad ? 1 : 0;
  }

  long audioAfterSeek = 0, jumpPauseGen = 0;
  int64_t lastVideoDts = INT64_MIN;
  bool awaitFirst = false;
  double firstVideoAt = 0;
  long lastSeekCount = 0;
  while (std::chrono::steady_clock::now() < endT)
  {
    if (abortClose && rel() >= pauseAt && pauseAt >= 0)
    {
      printf("%9.3f ABORT then Close\n", Now());
      double c0 = Now();
      d.Abort();
      d.Close();
      printf("%9.3f Abort+Close took %.2f s\n", Now(), Now() - c0);
      break;
    }
    if (!abortClose && pauseAt >= 0 && !paused && rel() < (resumeAt >= 0 ? resumeAt : 1e9) &&
        rel() >= pauseAt)
    {
      d.PauseStream(true);
      paused = true;
      printf("%9.3f PAUSE\n", Now());
    }
    if (paused && resumeAt >= 0 && rel() >= resumeAt)
    {
      d.PauseStream(false);
      paused = false;
      printf("%9.3f RESUME\n", Now());
    }
    if (zapAt >= 0 && !zapped && rel() >= zapAt)
    {
      zapped = true;
      double z0 = Now();
      // Close sends "stop": the server drops the prepared subscriptions as well
      if (!zapDirect)
        d.Close();
      bool ok = d.Open(zapCh);
      printf("%9.3f ZAP to %s ok=%d (%.2f s)\n", Now(), zapCh.c_str(), ok, Now() - z0);
    }
    if (catchupAt >= 0 && !caughtUp && rel() >= catchupAt)
    {
      caughtUp = true;
      printf("%9.3f CATCHUP behind-live-buffer %lld ms\n", Now(),
             (long long)d.TimeshiftBehindLiveMs());
      bool ok = d.SeekToWallTime(std::time(nullptr) - catchupBack);
      printf("%9.3f CATCHUP to now-%lds ok=%d\n", Now(), catchupBack, ok);
    }
    if (retuneAt >= 0 && !retuned && rel() >= retuneAt)
    {
      retuned = true;
      d.Retune();
      printf("%9.3f RETUNE requested\n", Now());
    }
    if (signalInfo && Now() - lastSigPrint >= 2.0)
    {
      lastSigPrint = Now();
      kodi::addon::PVRSignalStatus sg;
      kodi::addon::PVRDescrambleInfo di;
      d.CurrentSignal(sg);
      d.CurrentDescrambleInfo(di);
      printf("%9.3f SIGNAL snr %d signal %d ber %d unc %d | DESCRAMBLE caid %04X prov %X pid %d "
             "ecm %d ms hops %d sys '%s' reader '%s' from '%s' proto '%s'\n",
             Now(), sg.GetSNR(), sg.GetSignal(), sg.GetBER(), sg.GetUNC(), di.GetCAID(),
             di.GetProviderID(), di.GetPID(), di.GetECMTime(), di.GetHops(),
             di.GetCardSystem().c_str(), di.GetReader().c_str(), di.GetFrom().c_str(),
             di.GetProtocol().c_str());
    }
    double t = Now();
    DEMUX_PACKET* p = d.Read();
    double blocked = Now() - t;
    if (blocked > maxBlock)
      maxBlock = blocked;
    if (blocked > 0.5)
      printf("%9.3f Read() blocked %.2f s\n", Now(), blocked);
    if (!p)
    {
      nulls++;
      printf("%9.3f NULLPTR from Read (Kodi would end playback)\n", Now());
      break;
    }
    if (p->iStreamId == DEMUX_SPECIALID_STREAMCHANGE)
    {
      sc++;
      std::vector<kodi::addon::PVRStreamProperties> s;
      d.CurrentStreams(s);
      std::string vs;
      for (auto& x : s)
        if (x.GetCodecType() == PVR_CODEC_TYPE_VIDEO)
          vs = " video pid " + std::to_string(x.GetPID()) + " codec " +
               std::to_string(x.GetCodecId()) + " " + std::to_string(x.GetWidth()) + "x" +
               std::to_string(x.GetHeight());
        else if (x.GetCodecType() == PVR_CODEC_TYPE_SUBTITLE)
        {
          char b[96];
          snprintf(b, sizeof(b), " subtitle pid %u codec %d info %08x lang '%s'", x.GetPID(),
                   x.GetCodecId(), (unsigned)x.GetSubtitleInfo(), x.GetLanguage().c_str());
          vs += b;
        }
      printf("%9.3f STREAMCHANGE (%zu streams)%s\n", Now(), s.size(), vs.c_str());
    }
    else if (p->iSize == 0)
      empty++;
    else if (IsVideoPid(p->iStreamId))
    {
      video++;
      if (dv)
        fwrite(p->pData, 1, p->iSize, dv);
      if (ptsLog)
        fprintf(ptsLog, "%.3f %.3f %d wall %.3f\n", p->dts / 1000.0,
                p->pts == STREAM_NOPTS_VALUE ? -1.0 : p->pts / 1000.0, p->iSize, Now());
      if (p->iStreamId != lastVid)
      {
        printf("%9.3f VIDEO PID %d (was %d)\n", Now(), p->iStreamId, lastVid);
        lastVid = p->iStreamId;
      }
      // a jump of the video time (seek, return to live, new session) must start with a keyframe,
      // and the audio must follow
      if (lastVideoDts != INT64_MIN && std::llabs((long long)(p->dts - lastVideoDts)) > 500000)
      {
        seeksChecked++;
        awaitFirst = true;
        audioAfterSeek = 0;
        firstVideoAt = Now();
        jumpPauseGen = pauseGen;
        if (!IsKey(p))
        {
          nonKeyFirst++;
          printf(
              "%9.3f JUMP-CHECK video time stepped %.2f s -> %.2f s: first packet is NOT a "
              "keyframe (trick-play burst of the server after a seek to live is expected here)\n",
              Now(), lastVideoDts / 1e6, p->dts / 1e6);
        }
      }
      lastVideoDts = (int64_t)p->dts;
      double n = Now();
      if (n - lastVideo > 1.0)
        printf("%9.3f PICTURE after a gap of %.2f s (dts %.0f ms)\n", n, n - lastVideo,
               p->dts / 1000.0);
      lastVideo = n;
    }
    else if (p->iStreamId >= 2000)
    {
      dataCount[p->iStreamId]++;
      if (!dumpData.empty())
      {
        if (!ddata.count(p->iStreamId))
        {
          ddata[p->iStreamId] =
              fopen((dumpData + "." + std::to_string(p->iStreamId) + ".bin").c_str(), "wb");
          didx[p->iStreamId] =
              fopen((dumpData + "." + std::to_string(p->iStreamId) + ".idx").c_str(), "w");
        }
        fwrite(p->pData, 1, p->iSize, ddata[p->iStreamId]);
        fprintf(didx[p->iStreamId], "%.1f %.1f %d\n", p->dts / 1000.0,
                p->pts == STREAM_NOPTS_VALUE ? -1.0 : p->pts / 1000.0, p->iSize);
      }
    }
    else
    {
      audio++;
      if (awaitFirst)
        audioAfterSeek++;
    }
    if (awaitFirst && Now() - firstVideoAt > 1.5)
    {
      awaitFirst = false;
      if (audioAfterSeek < 20 && !pausedNow && pauseGen == jumpPauseGen)
      {
        audioMute++;
        printf("%9.3f JUMP-CHECK audio after the jump: only %ld packets in 1.5 s\n", Now(),
               audioAfterSeek);
      }
    }
    h.FreeDemuxPacket(p);
  }
  stopThreads = true;
  for (auto& t : threads)
    t.join();
  printf(
      "%9.3f END video=%ld audio=%ld empty=%ld streamchanges=%ld nullptr=%ld max-Read-block=%.2fs "
      "seeks ok/fail=%ld/%ld ctlops=%ld seekchecks=%ld nonkey-first=%ld audiomute=%ld\n",
      Now(), video, audio, empty, sc, nulls, maxBlock, (long)seekOk, (long)seekFail, (long)ctlOps,
      seeksChecked, nonKeyFirst, audioMute);
  for (auto& kv : dataCount)
    printf("%9.3f DATA stream %d: %ld packets\n", Now(), kv.first, kv.second);
  if (dv)
    fclose(dv);
  for (auto& kv : ddata)
    fclose(kv.second);
  for (auto& kv : didx)
    fclose(kv.second);
  if (ptsLog)
    fclose(ptsLog);
  if (!abortClose)
  {
    d.Close();
  }
  d.Shutdown();
  return nulls ? 1 : 0;
}
