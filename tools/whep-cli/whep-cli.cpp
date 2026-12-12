// whep-cli: test client for tvheadend WHEP (uses WHEPTransport, no Kodi dependencies)
#include "WHEPTransport.h"

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <netdb.h>
#include <openssl/evp.h>
#include <poll.h>
#include <rtc/rtc.hpp>
#include <set>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace tvheadend::whep;
using Clock = std::chrono::steady_clock;

struct StreamAcc
{
  uint64_t packets = 0, bytes = 0, keyframes = 0, bframes = 0, pframes = 0;
  int64_t firstUs = 0, firstKeyUs = 0, lastUs = 0;
  int64_t lastDts = NOPTS, lastPts = NOPTS, maxPts = NOPTS;
  uint64_t dtsBackwards = 0, ptsBackwards = 0, gaps = 0, noPts = 0, withPts = 0;
  int64_t maxGapTicks = 0;
  uint64_t ptsBelowDts = 0; ///< pts < dts (must not happen)
  Codec codec = Codec::Unknown;
  int64_t firstDts = NOPTS, lastDtsSeen = NOPTS;
  int64_t gapLimit = 0;
};

struct Phase
{
  std::string name;
  int64_t startUs = 0;
  uint32_t epoch = 0;
  StreamAcc v, a;
  int64_t tuneReplyUs = 0;
  int prepared = -1; ///< tune reply "prepared": -1 n/a
  int width = 0, height = 0;
  uint32_t minEpoch = 0; ///< ignore media of older epochs (the previous channel)
  std::map<std::string, StreamAcc> am; ///< audio tracks (mid) other than the first m-line ("audio")
};

/// per audio track over the whole run: packets, the largest wall clock gap between two packets
struct MidTotal
{
  uint64_t packets = 0;
  int64_t lastUs = 0, maxGapUs = 0, firstUs = 0, maxGapAtUs = 0;
  int bigGaps = 0; ///< gaps > 100 ms
  int64_t lastDts = NOPTS;
  uint64_t dtsBackwards = 0;
  Codec codec = Codec::Unknown;
  int channels = 0;
};
static std::map<std::string, MidTotal> g_mids;
static std::map<std::string, std::pair<FILE*, FILE*>> g_dumpAm; ///< mid -> (data, index)
static std::string g_dumpABase;
static int g_setChanges = 0;

static FILE *g_dumpV = nullptr, *g_dumpVIdx = nullptr;
static std::string g_audioDesc; ///< codec/channels/rate of the last audio frame
static std::set<std::string> g_audioDescs;
static int64_t g_lastDtsAny = NOPTS;

static const char* CodecName2(Codec c)
{
  switch (c)
  {
    case Codec::H264:
      return "H264";
    case Codec::H265:
      return "H265";
    case Codec::Opus:
      return "Opus";
    case Codec::Mpa:
      return "MP2";
    case Codec::Ac3:
      return "AC3";
    case Codec::Eac3:
      return "EAC3";
    case Codec::Aac:
      return "AAC";
    case Codec::Latm:
      return "LATM";
    default:
      return "-";
  }
}

static std::mutex g_mu;
static std::vector<Phase> g_phases;
/// --trace: one line per packet / marker (wall ms, stream, dts, pts, key, epoch)
static FILE* g_trace = nullptr;
static int64_t g_traceT0 = 0;
static void Trace(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void Trace(const char* fmt, ...)
{
  if (!g_trace)
    return;
  va_list ap;
  va_start(ap, fmt);
  fprintf(g_trace, "%.1f ", (WHEPTransport::NowUs() - g_traceT0) / 1000.0);
  vfprintf(g_trace, fmt, ap);
  fputc('\n', g_trace);
  va_end(ap);
}
static int64_t g_lastAvDts[2] = {NOPTS, NOPTS};

static void OnPacket(EsPacket&& p)
{
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_phases.empty())
    return;
  Phase& ph = g_phases.back();
  if (p.epoch < ph.minEpoch)
    return;
  const std::string mid = p.mid.empty() ? "audio" : p.mid;
  StreamAcc& s = p.stream == StreamType::Video ? ph.v : (mid == "audio" ? ph.a : ph.am[mid]);
  int64_t now = WHEPTransport::NowUs();
  if (p.stream == StreamType::Audio)
  {
    char b[128];
    snprintf(b, sizeof(b), "[%s] %s %dch %dHz idx %d pt %d", mid.c_str(), CodecName2(p.codec),
             p.channels, p.sampleRate, p.audioIndex, p.audioPt);
    if (g_audioDescs.insert(b).second)
      printf("  audio format: %s\n", b);
    g_audioDesc = b;
    s.codec = p.codec;
    MidTotal& mt = g_mids[mid];
    if (mt.packets && now - mt.lastUs > mt.maxGapUs)
    {
      mt.maxGapUs = now - mt.lastUs;
      mt.maxGapAtUs = now;
    }
    // > 100 ms of media time missing
    if (mt.packets && mt.lastDts != NOPTS && p.dts - mt.lastDts > 9000)
    {
      mt.bigGaps++;
      printf("  GAP on audio track %s: %.0f ms of media time (dts %.0f ms)\n", mid.c_str(),
             (p.dts - mt.lastDts) / 90.0, p.dts / 90.0);
    }
    if (!mt.packets)
      mt.firstUs = now;
    if (mt.lastDts != NOPTS && p.dts < mt.lastDts)
      mt.dtsBackwards++;
    mt.lastDts = p.dts;
    mt.lastUs = now;
    mt.packets++;
    mt.codec = p.codec;
    mt.channels = p.channels;
    if (!g_dumpABase.empty())
    {
      auto& d = g_dumpAm[mid];
      if (!d.first)
      {
        d.first = fopen((g_dumpABase + "." + mid).c_str(), "wb");
        d.second = fopen((g_dumpABase + "." + mid + ".idx").c_str(), "w");
      }
      fwrite(p.data.data(), 1, p.data.size(), d.first);
      fprintf(d.second, "%" PRId64 " %zu %s %d %d\n", p.dts, p.data.size(), CodecName2(p.codec),
              p.channels, p.sampleRate);
    }
  }
  else if (g_dumpV)
  {
    fwrite(p.data.data(), 1, p.data.size(), g_dumpV);
    fprintf(g_dumpVIdx, "%" PRId64 " %" PRId64 " %zu %d %c\n", p.dts, p.pts, p.data.size(),
            p.keyframe ? 1 : 0, p.frameType);
  }
  g_lastDtsAny = p.dts;
  Trace("%c %" PRId64 " %" PRId64 " %d %u %zu", p.stream == StreamType::Video ? 'V' : 'A', p.dts,
        p.pts == NOPTS ? p.dts : p.pts, p.keyframe ? 1 : 0, p.epoch, p.data.size());
  if (p.stream == StreamType::Video && p.keyframe && p.width)
  {
    static std::string lastVid;
    char b[160];
    double sar = p.sarNum && p.sarDen ? double(p.sarNum) / p.sarDen : 1.0;
    snprintf(b, sizeof(b), "%dx%d sar %d:%d display aspect %.3f fps %.3f", p.width, p.height,
             p.sarNum, p.sarDen, p.width * sar / p.height,
             p.fpsDen ? double(p.fpsNum) / p.fpsDen : 0.0);
    if (lastVid != b)
    {
      printf("  video format: %s\n", b);
      lastVid = b;
    }
  }
  if (!s.firstUs)
    s.firstUs = now;
  if (p.keyframe && !s.firstKeyUs)
    s.firstKeyUs = now;
  s.lastUs = now;
  s.packets++;
  s.bytes += p.data.size();
  if (p.stream == StreamType::Video)
  {
    s.codec = p.codec;
    if (p.keyframe && p.width)
    {
      ph.width = p.width;
      ph.height = p.height;
    }
    if (p.pts != NOPTS && p.pts < p.dts)
      s.ptsBelowDts++;
    if (p.keyframe)
      s.keyframes++;
    else if (p.frameType == 'B')
      s.bframes++;
    else
      s.pframes++;
  }
  if (s.firstDts == NOPTS)
    s.firstDts = p.dts;
  s.lastDtsSeen = p.dts;
  if (s.lastDts != NOPTS)
  {
    if (p.dts < s.lastDts)
      s.dtsBackwards++;
    int64_t d = p.dts - s.lastDts;
    int64_t lim = p.stream == StreamType::Video ? 90000 / 10 : 90000 / 15; // 100 ms / 66 ms
    if (d > lim)
    {
      s.gaps++;
      s.maxGapTicks = std::max(s.maxGapTicks, d);
    }
  }
  s.lastDts = p.dts;
  if (p.pts == NOPTS)
    s.noPts++;
  else
  {
    s.withPts++;
    if (s.lastPts != NOPTS && p.pts < s.lastPts)
      s.ptsBackwards++;
    s.lastPts = p.pts;
  }
  g_lastAvDts[p.stream == StreamType::Video ? 0 : 1] = p.dts;
}

static void PrintStream(const char* name,
                        const StreamAcc& s,
                        int64_t t0,
                        double secs,
                        const StreamStats& st,
                        const char* codec)
{
  if (!s.packets)
  {
    printf("  %s: NO PACKETS\n", name);
    return;
  }
  double dur = (s.lastUs - s.firstUs) / 1e6;
  if (dur <= 0)
    dur = secs;
  double mediaDur = (s.lastDtsSeen - s.firstDts) / 90000.0;
  printf("  %s (%s): %" PRIu64 " units, %.1f/s, %.0f kbit/s, first at +%.0f ms", name, codec,
         s.packets, s.packets / dur, s.bytes * 8 / dur / 1000, (s.firstUs - t0) / 1000.0);
  if (s.firstKeyUs)
    printf(", first keyframe +%.0f ms", (s.firstKeyUs - t0) / 1000.0);
  printf("\n");
  printf("      media time %.2f s over %.2f s wall; dts backwards %" PRIu64 ", gaps>limit %" PRIu64
         " (max %.0f ms)\n",
         mediaDur, dur, s.dtsBackwards, s.gaps, s.maxGapTicks / 90.0);
  if (!strcmp(name, "video"))
    printf("      frames: I %" PRIu64 " P %" PRIu64 " B %" PRIu64 "; pts: %s (present %" PRIu64
           ", absent %" PRIu64 ", pts backwards %" PRIu64 ")\n",
           s.keyframes, s.pframes, s.bframes, s.withPts ? "from the server" : "NOPTS (DTS only)",
           s.withPts, s.noPts, s.ptsBackwards);
  printf("      rtp: %" PRIu64 " pkts, lost %" PRIu64 ", nack %" PRIu64 ", retransmits rx %" PRIu64
         ", reorder-recovered %" PRIu64 ", late/dup %" PRIu64 ", dropped units %" PRIu64
         ", sim-dropped %" PRIu64 ", sim-reordered %" PRIu64 ", PLI %" PRIu64 "\n",
         st.rtpPackets, st.lost, st.nackSent, st.retransmitsReceived, st.reorderedRecovered,
         st.late, st.droppedUnits, st.simDropped, st.simReordered, st.pliSent);
}

// ---- minimal HTSP client: getTicket whep=1 (the addon does the same over its own connection)
struct HtspClient
{
  int fd = -1;
  uint32_t seq = 0;
  std::string user, pass, host;
  int port = 0;
  bool authed = false;

  static void Put(std::string& o, int type, const std::string& k, const std::string& v)
  {
    o.push_back(static_cast<char>(type));
    o.push_back(static_cast<char>(k.size()));
    uint32_t l = htonl(static_cast<uint32_t>(v.size()));
    o.append(reinterpret_cast<char*>(&l), 4);
    o += k;
    o += v;
  }
  static std::string U32(uint32_t v)
  {
    std::string d;
    while (v)
    {
      d.push_back(static_cast<char>(v & 255));
      v >>= 8;
    }
    return d;
  }
  bool ReadN(void* b, size_t n)
  {
    char* p = static_cast<char*>(b);
    while (n)
    {
      struct pollfd pf = {fd, POLLIN, 0};
      if (poll(&pf, 1, 5000) != 1)
        return false;
      ssize_t r = recv(fd, p, n, 0);
      if (r <= 0)
        return false;
      p += r;
      n -= static_cast<size_t>(r);
    }
    return true;
  }
  static std::map<std::string, std::string> Parse(const std::string& b)
  {
    std::map<std::string, std::string> m;
    size_t i = 0;
    while (i + 6 <= b.size())
    {
      size_t nl = static_cast<uint8_t>(b[i + 1]);
      uint32_t dl;
      memcpy(&dl, b.data() + i + 2, 4);
      dl = ntohl(dl);
      i += 6;
      if (i + nl + dl > b.size())
        break;
      m[b.substr(i, nl)] = b.substr(i + nl, dl);
      i += nl + dl;
    }
    return m;
  }
  bool Call(const std::string& method,
            const std::vector<std::pair<std::string, std::string>>& fields,
            std::map<std::string, std::string>& reply)
  {
    std::string body;
    Put(body, 3, "method", method);
    for (auto& f : fields)
      Put(body, f.first[0] == '#' ? 2 : (f.first[0] == '$' ? 4 : 3), f.first.substr(1), f.second);
    uint32_t s = ++seq;
    Put(body, 2, "seq", U32(s));
    uint32_t l = htonl(static_cast<uint32_t>(body.size()));
    std::string msg(reinterpret_cast<char*>(&l), 4);
    msg += body;
    if (send(fd, msg.data(), msg.size(), MSG_NOSIGNAL) != static_cast<ssize_t>(msg.size()))
      return false;
    for (;;)
    {
      uint32_t n;
      if (!ReadN(&n, 4))
        return false;
      n = ntohl(n);
      std::string b(n, 0);
      if (!ReadN(&b[0], n))
        return false;
      reply = Parse(b);
      auto it = reply.find("seq");
      if (it != reply.end())
      {
        uint32_t v = 0;
        for (size_t i = it->second.size(); i-- > 0;)
          v = (v << 8) | static_cast<uint8_t>(it->second[i]);
        if (v == s)
          return true;
      }
    }
  }
  bool Connect()
  {
    struct addrinfo hints = {}, *res = nullptr;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res) != 0)
      return false;
    fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    bool ok = fd >= 0 && connect(fd, res->ai_addr, res->ai_addrlen) == 0;
    freeaddrinfo(res);
    return ok;
  }
  std::string Ticket()
  {
    std::map<std::string, std::string> r;
    if (fd < 0 && !Connect())
      return "";
    if (!authed)
    {
      if (!Call("hello", {{"#htspversion", U32(40)}, {"!clientname", "whep-cli"}}, r) ||
          !r.count("challenge"))
        return "";
      std::string in = pass + r["challenge"];
      unsigned char md[64];
      unsigned int mdl = 0;
      EVP_Digest(in.data(), in.size(), md, &mdl, EVP_sha1(), nullptr);
      if (!Call("authenticate",
                {{"!username", user}, {"$digest", std::string(reinterpret_cast<char*>(md), mdl)}},
                r) ||
          r.count("noaccess"))
        return "";
      authed = true;
    }
    if (!Call("getTicket", {{"#whep", U32(1)}}, r) || !r.count("ticket"))
      return "";
    return r["ticket"];
  }
};


// ---------------------------------------------------------------------------------------------
// --raw: minimal standalone WHEP client for the RFC 2250 formats (MPV = MPEG-1/2 video payload
// type 32, MP2T = MPEG-2 transport stream payload type 33). WHEPTransport does not know them, so
// this mode talks to the server with plain libdatachannel: offer = H264 video m-line + MPV m-line
// + MP2T m-line (+ the control DataChannel), the RTP payloads are depacketized here and dumped:
//   <prefix>.m2v  the MPEG video elementary stream (MPV payloads, 4 byte video header stripped)
//   <prefix>.ts   the transport stream of the MP2T track (the payloads as they are)
// usage: whep-cli --raw <base-url> <channel> <prefix> [seconds] [--no-mpv] [--no-mp2t] [--no-h264]
// ---------------------------------------------------------------------------------------------
namespace
{
static std::atomic<int64_t> g_rawStartUs{0}; ///< first start event after the tune request
/// steady clock us of the (first) RAW_TUNE request, 0 none
static std::atomic<int64_t> g_rawTuneUs{0};
struct RawStat
{
  int64_t tuneFirstUs = 0; ///< first packet after the tune request (us after it)
  std::mutex mu;
  FILE* f = nullptr;
  uint64_t packets = 0, bytes = 0, markers = 0, seqGaps = 0, lost = 0, badTs = 0, extPkts = 0,
           mpvT = 0, mpvS = 0, mpvB = 0;
  uint64_t pic[5] = {0, 0, 0, 0, 0};
  int pt = -1;
  int pts = -1; // pts-offset ext
  int lastSeq = -1;
  uint32_t lastTs = 0;
  bool haveTs = false;
  uint64_t tsBackwards = 0;
  int32_t firstOff = 0;
  std::string name;
};

struct RtpView
{
  int pt = 0, seq = 0, mark = 0;
  uint32_t ts = 0;
  const uint8_t* pl = nullptr;
  size_t len = 0;
  const uint8_t* ext = nullptr; // one byte header extension payload area
  size_t extLen = 0;
};

static bool ParseRtp(const rtc::binary& m, RtpView& v)
{
  const uint8_t* d = reinterpret_cast<const uint8_t*>(m.data());
  if (m.size() < 12 || (d[0] >> 6) != 2 || ((d[1] & 0x7f) >= 72 && (d[1] & 0x7f) <= 76))
    return false; // not RTP (RTCP 200..204 shows up as pt 72..76 here)
  size_t hl = 12 + 4 * (d[0] & 15);
  if (d[0] & 0x10)
  {
    if (m.size() < hl + 4)
      return false;
    size_t el = 4 * ((d[hl + 2] << 8) | d[hl + 3]);
    v.ext = d + hl + 4;
    v.extLen = el;
    hl += 4 + el;
  }
  if (hl > m.size())
    return false;
  size_t padLen = (d[0] & 0x20) ? d[m.size() - 1] : 0;
  v.mark = d[1] >> 7;
  v.pt = d[1] & 127;
  v.seq = (d[2] << 8) | d[3];
  v.ts = (uint32_t(d[4]) << 24) | (d[5] << 16) | (d[6] << 8) | d[7];
  v.pl = d + hl;
  v.len = m.size() - hl - padLen;
  return true;
}

static void RawSeq(RawStat& st, const RtpView& v)
{
  if (int64_t t = g_rawTuneUs.load(); t && g_rawStartUs.load() && !st.tuneFirstUs)
  {
    int64_t d = WHEPTransport::NowUs() - t;
    if (d > 0)
      st.tuneFirstUs = d;
  }
  if (st.lastSeq >= 0)
  {
    int gap = (v.seq - st.lastSeq - 1) & 0xffff;
    if (gap > 0 && gap < 1000)
    {
      st.seqGaps++;
      st.lost += gap;
    }
  }
  st.lastSeq = v.seq;
  st.packets++;
  st.bytes += v.len;
  if (v.mark)
    st.markers++;
}

static std::string HttpPost(const std::string& base,
                            const std::string& path,
                            const std::string& body,
                            std::string& location)
{
  std::string host = base;
  if (host.compare(0, 7, "http://") == 0)
    host = host.substr(7);
  std::string hp = host.substr(0, host.find('/'));
  std::string h = hp;
  int port = 80;
  size_t c = hp.find(':');
  if (c != std::string::npos)
  {
    h = hp.substr(0, c);
    port = atoi(hp.c_str() + c + 1);
  }
  struct addrinfo hints = {}, *res = nullptr;
  hints.ai_socktype = SOCK_STREAM;
  if (getaddrinfo(h.c_str(), std::to_string(port).c_str(), &hints, &res) != 0)
    return "";
  int fd = socket(res->ai_family, SOCK_STREAM, 0);
  if (connect(fd, res->ai_addr, res->ai_addrlen) != 0)
  {
    close(fd);
    freeaddrinfo(res);
    return "";
  }
  freeaddrinfo(res);
  std::string req =
      "POST " + path + " HTTP/1.0\r\nHost: " + hp +
      "\r\nContent-Type: application/sdp\r\nContent-Length: " + std::to_string(body.size()) +
      "\r\n\r\n" + body;
  if (write(fd, req.data(), req.size()) != (ssize_t)req.size())
  {
    close(fd);
    return "";
  }
  std::string resp;
  char buf[4096];
  ssize_t n;
  while ((n = read(fd, buf, sizeof(buf))) > 0)
    resp.append(buf, n);
  close(fd);
  size_t he = resp.find("\r\n\r\n");
  if (he == std::string::npos)
    return "";
  std::string head = resp.substr(0, he);
  printf("HTTP %s\n", head.substr(0, head.find("\r\n")).c_str());
  size_t lp = head.find("Location: ");
  if (lp != std::string::npos)
    location = head.substr(lp + 10, head.find("\r\n", lp) - lp - 10);
  return resp.substr(he + 4);
}

static int RawMain(int argc, char** argv)
{
  if (argc < 5)
  {
    fprintf(stderr, "usage: whep-cli --raw <base-url> <channel> <prefix> [seconds] [--no-mpv] "
                    "[--no-mp2t] [--no-h264]\n");
    return 2;
  }
  std::string base = argv[2], channel = argv[3], prefix = argv[4];
  double seconds = 10;
  bool useMpv = true, useTs = true, useH264 = true;
  for (int i = 5; i < argc; i++)
  {
    std::string a = argv[i];
    if (a == "--no-mpv")
      useMpv = false;
    else if (a == "--no-mp2t")
      useTs = false;
    else if (a == "--no-h264")
      useH264 = false;
    else
      seconds = atof(a.c_str());
  }
  static const char* PTS_URN = "urn:tvheadend:rtp-hdrext:pts-offset";
  rtc::Configuration cfg;
  cfg.disableAutoNegotiation = true;
  auto pc = std::make_shared<rtc::PeerConnection>(cfg);
  RawStat h264, mpv, mp2t;
  h264.name = "H264";
  mpv.name = "MPV";
  mp2t.name = "MP2T";
  std::string ctl;
  std::mutex ctlMu;
  // mid -> (packets, pt) of the audio m-lines from the server offers
  std::map<std::string, std::pair<uint64_t, int>> audioMids;
  std::mutex audMu;
  int offers = 0;
  bool reneg = std::getenv("RAW_RENEG") != nullptr;

  auto dc = pc->createDataChannel("tvh-control");
  auto jsonStr = [](const std::string& t, const char* key) -> std::string
  {
    size_t p = t.find(std::string("\"") + key + "\":\"");
    if (p == std::string::npos)
      return "";
    p += strlen(key) + 4;
    std::string o;
    for (; p < t.size() && t[p] != '"'; p++)
    {
      if (t[p] == '\\' && p + 1 < t.size())
      {
        p++;
        o += t[p] == 'n' ? '\n' : (t[p] == 'r' ? '\r' : t[p]);
      }
      else
        o += t[p];
    }
    return o;
  };
  pc->onTrack(
      [&](std::shared_ptr<rtc::Track> tr)
      {
        // audio m-lines which the server adds by renegotiation
        std::string mid = tr->mid();
        if (tr->description().type() != "audio")
          return;
        {
          std::lock_guard<std::mutex> lk(audMu);
          audioMids[mid] = {0, -1};
        }
        tr->onMessage(
            [&audioMids, &audMu, mid](rtc::binary m)
            {
              RtpView v;
              if (!ParseRtp(m, v))
                return;
              std::lock_guard<std::mutex> lk(audMu);
              audioMids[mid].first++;
              audioMids[mid].second = v.pt;
            },
            [](std::string) {});
        static std::vector<std::shared_ptr<rtc::Track>> keep;
        keep.push_back(tr);
      });
  dc->onMessage(
      [&](std::variant<rtc::binary, std::string> m)
      {
        if (std::holds_alternative<std::string>(m))
        {
          const std::string& t = std::get<std::string>(m);
          {
            std::lock_guard<std::mutex> lk(ctlMu);
            ctl += t + "\n";
          }
          if (t.find("\"type\":\"start\"") != std::string::npos)
          {
            printf("START EVENT: %s\n", t.c_str());
            if (g_rawTuneUs.load() && !g_rawStartUs.load())
            {
              g_rawStartUs = WHEPTransport::NowUs();
              printf("ZAP start event %.0f ms after the tune request\n",
                     (g_rawStartUs - g_rawTuneUs) / 1000.0);
            }
          }
          if (t.find("\"type\":\"reply\"") != std::string::npos && getenv("RAW_SHOW_REPLY"))
            printf("REPLY %s\n", t.c_str());
          if (t.find("\"type\":\"descramble\"") != std::string::npos)
            printf("DESCRAMBLE EVENT: %s\n", t.c_str());
          if (t.find("\"type\":\"offer\"") != std::string::npos)
          {
            std::string sdp = jsonStr(t, "sdp");
            offers++;
            size_t nm = 0, p = 0;
            while ((p = sdp.find("\nm=", p)) != std::string::npos)
            {
              nm++;
              p++;
            }
            printf("SERVER OFFER #%d: %zu m-lines\n", offers, nm);
            try
            {
              pc->setRemoteDescription(rtc::Description(sdp, rtc::Description::Type::Offer));
              pc->setLocalDescription(rtc::Description::Type::Answer);
              std::string ans = std::string(*pc->localDescription());
              std::string esc;
              for (char c : ans)
                esc += c == '\n' ? "\\n" : (c == '\r' ? "\\r" : std::string(1, c));
              dc->send(std::string("{\"type\":\"answer\",\"sdp\":\"") + esc + "\"}");
            }
            catch (const std::exception& e)
            {
              printf("answer failed: %s\n", e.what());
            }
          }
        }
      });
  dc->onOpen(
      [&]()
      {
        dc->send(std::string(reneg ? "{\"id\":1,\"type\":\"hello\",\"caps\":[\"renegotiation\","
                                     "\"audio-tracks\",\"bframes\"]}"
                                   : "{\"type\":\"hello\",\"caps\":[]}"));
      });

  std::shared_ptr<rtc::Track> tH, tM, tT;
  if (useH264)
  {
    rtc::Description::Video v("video", rtc::Description::Direction::RecvOnly);
    v.addH264Codec(96, "profile-level-id=42e01f;packetization-mode=1;level-asymmetry-allowed=1");
    tH = pc->addTrack(v);
  }
  if (useMpv)
  {
    rtc::Description::Video v("mpv", rtc::Description::Direction::RecvOnly);
    v.addVideoCodec(32, "MPV");
    v.addExtMap(rtc::Description::Entry::ExtMap(5, PTS_URN));
    tM = pc->addTrack(v);
  }
  if (useTs)
  {
    rtc::Description::Video v("mp2t", rtc::Description::Direction::RecvOnly);
    v.addVideoCodec(33, "MP2T");
    tT = pc->addTrack(v);
  }
  if (reneg)
  {
    rtc::Description::Audio a("audio", rtc::Description::Direction::RecvOnly);
    a.addAudioCodec(14, "MPA");
    a.addAudioCodec(100, "ac3");
    a.addOpusCodec(111);
    auto ta = pc->addTrack(a);
    audioMids["audio"] = {0, -1};
    ta->onMessage(
        [&audioMids, &audMu](rtc::binary m)
        {
          RtpView v;
          if (!ParseRtp(m, v))
            return;
          std::lock_guard<std::mutex> lk(audMu);
          audioMids["audio"].first++;
          audioMids["audio"].second = v.pt;
        },
        [](std::string) {});
    static std::shared_ptr<rtc::Track> keepA;
    keepA = ta;
  }
  mpv.f = fopen((prefix + ".m2v").c_str(), "wb");
  mp2t.f = fopen((prefix + ".ts").c_str(), "wb");
  const bool wantPtsExt = true;
  (void)wantPtsExt;
  if (tM)
    tM->onMessage(
        [&](rtc::binary m)
        {
          RtpView v;
          if (!ParseRtp(m, v) || v.len < 4)
            return;
          std::lock_guard<std::mutex> lk(mpv.mu);
          RawSeq(mpv, v);
          mpv.pt = v.pt;
          // RFC 2250 3.4: MBZ(5) T(1) TR(10) | AN N S B E P(3) | FBV BFC FFV FFC
          bool T = v.pl[0] & 4;
          int P = v.pl[2] & 7;
          size_t hl = 4;
          if (T)
          {
            mpv.mpvT++;
            hl += 4;
          }
          if (v.pl[2] & 0x20)
            mpv.mpvS++;
          if (v.pl[2] & 0x10)
            mpv.mpvB++;
          if (v.len < hl)
            return;
          if (v.mark && P >= 1 && P <= 4)
            mpv.pic[P]++;
          if (v.ext && v.extLen >= 4 && (v.ext[0] >> 4) == 5)
            mpv.extPkts++;
          if (mpv.haveTs && int32_t(v.ts - mpv.lastTs) < 0)
            mpv.tsBackwards++;
          mpv.lastTs = v.ts;
          mpv.haveTs = true;
          fwrite(v.pl + hl, 1, v.len - hl, mpv.f);
        },
        [](std::string) {});
  if (tT)
    tT->onMessage(
        [&](rtc::binary m)
        {
          RtpView v;
          if (!ParseRtp(m, v))
            return;
          std::lock_guard<std::mutex> lk(mp2t.mu);
          RawSeq(mp2t, v);
          mp2t.pt = v.pt;
          if (v.len % 188)
            mp2t.badTs++;
          for (size_t o = 0; o + 188 <= v.len; o += 188)
            if (v.pl[o] != 0x47)
              mp2t.badTs++;
          fwrite(v.pl, 1, v.len, mp2t.f);
        },
        [](std::string) {});
  if (tH)
    tH->onMessage(
        [&](rtc::binary m)
        {
          RtpView v;
          if (!ParseRtp(m, v))
            return;
          std::lock_guard<std::mutex> lk(h264.mu);
          RawSeq(h264, v);
          h264.pt = v.pt;
        },
        [](std::string) {});

  std::mutex gm;
  std::atomic<bool> gathered{false};
  pc->onGatheringStateChange(
      [&](rtc::PeerConnection::GatheringState s)
      {
        if (s == rtc::PeerConnection::GatheringState::Complete)
          gathered = true;
      });
  pc->setLocalDescription();
  for (int i = 0; i < 100 && !gathered; i++)
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  std::string offer = std::string(*pc->localDescription());
  std::string loc;
  if (getenv("RAW_SHOW_SDP"))
    printf("OFFER\n%s\n", offer.c_str());
  std::string answer = HttpPost(base, "/whep/channel/" + channel, offer, loc);
  if (answer.empty())
  {
    fprintf(stderr, "no answer\n");
    return 1;
  }
  if (getenv("RAW_SHOW_SDP"))
    printf("ANSWER SDP\n%s\n", answer.c_str());
  {
    // which m-lines did the server answer (port != 0, sendonly)?
    size_t p = 0;
    while ((p = answer.find("\nm=", p)) != std::string::npos)
    {
      size_t e = answer.find('\r', p + 1);
      printf("ANSWER %s\n", answer.substr(p + 1, e - p - 1).c_str());
      p = e;
    }
  }
  pc->setRemoteDescription(rtc::Description(answer, rtc::Description::Type::Answer));
  auto t0 = Clock::now();
  // RAW_TUNE=ch1,ch2: tune over the control DataChannel every <seconds>/(n+1) s
  std::vector<std::string> tunes;
  if (const char* e = std::getenv("RAW_TUNE"))
  {
    std::string l = e;
    size_t p = 0;
    while (p < l.size())
    {
      size_t q = l.find(',', p);
      tunes.push_back(l.substr(p, q == std::string::npos ? std::string::npos : q - p));
      p = q == std::string::npos ? l.size() : q + 1;
    }
  }
  auto snap = [&](const char* what)
  {
    printf("-- %s: H264 %llu pkts, MPV %llu pkts, MP2T %llu pkts\n", what,
           (unsigned long long)h264.packets, (unsigned long long)mpv.packets,
           (unsigned long long)mp2t.packets);
  };
  size_t nextTune = 0;
  while (std::chrono::duration<double>(Clock::now() - t0).count() < seconds)
  {
    double el = std::chrono::duration<double>(Clock::now() - t0).count();
    if (nextTune < tunes.size() && el >= (nextTune + 1) * seconds / (tunes.size() + 1))
    {
      snap("before tune");
      printf("TUNE %s\n", tunes[nextTune].c_str());
      if (nextTune == 0)
        g_rawTuneUs = WHEPTransport::NowUs();
      {
        // RAW_TUNE entry "channel" or "channel|profile" (control channel tune.profile)
        std::string ch = tunes[nextTune], prof;
        size_t bar = ch.find('|');
        if (bar != std::string::npos)
        {
          prof = ch.substr(bar + 1);
          ch = ch.substr(0, bar);
        }
        dc->send(std::string("{\"id\":") + std::to_string(10 + nextTune) +
                 ",\"type\":\"tune\",\"channel\":\"" + ch + "\"" +
                 (bar != std::string::npos ? ",\"profile\":\"" + prof + "\"" : std::string()) +
                 "}");
      }
      nextTune++;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  for (RawStat* s : {&h264, &mpv, &mp2t})
  {
    std::lock_guard<std::mutex> lk(s->mu);
    if (s->tuneFirstUs)
      printf("ZAP %s first packet %.0f ms after the tune request\n", s->name.c_str(),
             s->tuneFirstUs / 1000.0);
    printf("%-5s pt %d packets %llu bytes %llu markers %llu seq-gaps %llu lost %llu",
           s->name.c_str(), s->pt, (unsigned long long)s->packets, (unsigned long long)s->bytes,
           (unsigned long long)s->markers, (unsigned long long)s->seqGaps,
           (unsigned long long)s->lost);
    if (s == &mpv)
      printf(" | pictures I %llu P %llu B %llu | T-bit %llu seq-hdr pkts %llu slice-start pkts "
             "%llu pts-ext pkts %llu ts-backwards %llu",
             (unsigned long long)s->pic[1], (unsigned long long)s->pic[2],
             (unsigned long long)s->pic[3], (unsigned long long)s->mpvT,
             (unsigned long long)s->mpvS, (unsigned long long)s->mpvB,
             (unsigned long long)s->extPkts, (unsigned long long)s->tsBackwards);
    if (s == &mp2t)
      printf(" | bad-ts-packets %llu", (unsigned long long)s->badTs);
    printf("\n");
  }
  {
    std::lock_guard<std::mutex> lk(audMu);
    for (auto& a : audioMids)
      printf("AUDIO m-line %s (renegotiated): %llu packets, pt %d\n", a.first.c_str(),
             (unsigned long long)a.second.first, a.second.second);
  }
  {
    std::lock_guard<std::mutex> lk(ctlMu);
    FILE* cf = fopen((prefix + ".ctl").c_str(), "w");
    if (cf)
    {
      fputs(ctl.c_str(), cf);
      fclose(cf);
    }
  }
  if (!loc.empty())
  {
    // DELETE is not needed: closing the PeerConnection ends the session
  }
  pc->close();
  if (mpv.f)
    fclose(mpv.f);
  if (mp2t.f)
    fclose(mp2t.f);
  return 0;
}
} // namespace

static void Usage()
{
  fprintf(
      stderr,
      "usage: whep-cli <base-url> <channel> [--seconds N] [--tune CH]... [--dwell S] [--user U "
      "--pass P]\n"
      "                [--ca-file PEM] [--no-tls-verify] [--ticket T] [--htsp-ticket host:port "
      "user pass] [--ticket-mode garbage|none]\n"
      "                [--prepare-next] [--no-h265] [--no-reconnect] [--session-post] [--no-caps]\n"
      "                [--no-nack] [--simulate-loss PCT] [--simulate-reorder PCT] [--seed N] "
      "[--wait MS]\n"
      "                [--no-audio-passthrough] [--no-timeshift] [--no-reneg] [--best-only] "
      "[--lang L] [--reneg-drop]\n"
      "                [--dump-audio FILE (FILE.<mid>)] [--dump-video FILE]\n"
      "                [--steps "
      "wait:S,pause:S,resume,seek:REL_S,seekabs:S,live,audio:IDX,speed:PCT,tune:CH,status]\n"
      "                [--simulate-burst N] [--simulate-reorder-ms MS] [--stats-interval S] [-v] | "
      "--selftest\n");
}


static const char* CodecName(Codec c)
{
  return c == Codec::H265 ? "H265" : (c == Codec::H264 ? "H264" : "-");
}

int main(int argc, char** argv)
{
  if (argc >= 2 && std::string(argv[1]) == "--raw")
    return RawMain(argc, argv);
  Config cfg;
  cfg.channelPost = true;
  std::string channel;
  std::vector<std::string> tunes;
  double seconds = 10, dwell = 5;
  bool verbose = false, prepareNext = false, reconnect = true;
  std::string ticketMode, steps;
  HtspClient htsp;
  bool useHtsp = false;
  std::vector<std::string> pos;
  for (int i = 1; i < argc; i++)
  {
    std::string a = argv[i];
    auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : (Usage(), exit(2), ""); };
    if (a == "--selftest")
    {
      std::string out;
      int f = WHEPTransport::SelfTest(out);
      printf("self test:\n%s%s\n", out.c_str(), f ? "FAILED" : "all passed");
      return f ? 1 : 0;
    }
    else if (a == "--seconds")
      seconds = atof(next().c_str());
    else if (a == "--tune")
      tunes.push_back(next());
    else if (a == "--dwell")
      dwell = atof(next().c_str());
    else if (a == "--user")
      cfg.user = next();
    else if (a == "--ca-file")
      cfg.caFile = next();
    else if (a == "--no-tls-verify")
      cfg.tlsVerify = false;
    else if (a == "--pass")
      cfg.pass = next();
    else if (a == "--ticket")
      cfg.ticket = next();
    else if (a == "--htsp-ticket")
    {
      std::string hp = next();
      htsp.user = next();
      htsp.pass = next();
      size_t c = hp.rfind(':');
      htsp.host = hp.substr(0, c);
      htsp.port = atoi(hp.c_str() + c + 1);
      useHtsp = true;
    }
    else if (a == "--ticket-mode")
      ticketMode = next();
    else if (a == "--prepare-next")
      prepareNext = true;
    else if (a == "--no-h265")
      cfg.offerH265 = false;
    else if (a == "--no-reconnect")
      reconnect = false;
    else if (a == "--channel-post")
      cfg.channelPost = true;
    else if (a == "--session-post")
      cfg.channelPost = false;
    else if (a == "--no-caps")
      cfg.caps.clear();
    else if (a == "--no-nack")
      cfg.sendNack = false;
    else if (a == "--simulate-loss")
      cfg.simulateLoss = atof(next().c_str()) / 100.0;
    else if (a == "--simulate-reorder")
      cfg.simulateReorder = atof(next().c_str()) / 100.0;
    else if (a == "--seed")
      cfg.simulateSeed = static_cast<uint32_t>(atol(next().c_str()));
    else if (a == "--wait")
      cfg.reorderWaitMs = atoi(next().c_str());
    else if (a == "--no-anchors")
      cfg.useAnchors = false;
    else if (a == "--no-reneg")
      cfg.renegotiation = false;
    else if (a == "--best-only")
      cfg.audioAllTracks = false;
    else if (a == "--lang")
      cfg.audioLang = next();
    else if (a == "--reneg-drop")
      cfg.renegDropAnswer = true;
    else if (a == "--no-audio-passthrough")
      cfg.audioPassthrough = false;
    else if (a == "--no-timeshift")
      cfg.caps.erase(std::remove(cfg.caps.begin(), cfg.caps.end(), "timeshift"), cfg.caps.end());
    else if (a == "--dump-audio")
    {
      g_dumpABase = next(); // one file per audio track: FILE.<mid>
    }
    else if (a == "--dump-video")
    {
      std::string f = next();
      g_dumpV = fopen(f.c_str(), "wb");
      g_dumpVIdx = fopen((f + ".idx").c_str(), "w");
    }
    else if (a == "--recording")
      // POST /whep/recording/<id|uuid>; <channel> is then ignored
      cfg.recordingId = next();
    else if (a == "--steps")
      steps = next();
    else if (a == "--trace")
    {
      g_trace = fopen(next().c_str(), "w");
      g_traceT0 = WHEPTransport::NowUs();
    }
    else if (a == "--simulate-burst")
      cfg.simulateBurst = atoi(next().c_str());
    else if (a == "--simulate-reorder-ms")
      cfg.simulateReorderMs = atoi(next().c_str());
    else if (a == "-v")
      verbose = true;
    else if (a.size() > 1 && a[0] == '-')
    {
      Usage();
      return 2;
    }
    else
      pos.push_back(a);
  }
  if (!cfg.recordingId.empty() && pos.size() == 1)
    pos.push_back("recording");
  if (pos.size() < 2)
  {
    Usage();
    return 2;
  }
  cfg.baseUrl = pos[0];
  channel = pos[1];
  int ticketCalls = 0;
  if (useHtsp)
    cfg.ticketProvider = [&]() -> std::string
    {
      ticketCalls++;
      if (ticketMode == "garbage")
        return "0123456789abcdef0123456789abcdef01234567";
      if (ticketMode == "none")
        return "";
      return htsp.Ticket();
    };

  std::unique_ptr<WHEPTransport> tr;
  std::atomic<int> startNoVideo{0}; // start events without video
  auto makeTransport = [&]()
  {
    tr.reset(new WHEPTransport(cfg));
    tr->SetLogCallback(
        [verbose](int lvl, const std::string& m)
        {
          if (lvl <= (verbose ? 3 : 2))
            fprintf(stderr, "[%d] %s\n", lvl, m.c_str());
        });
    tr->SetPacketCallback(OnPacket);
    tr->SetStartCallback(
        [&](const StartEvent& e)
        {
          if (e.videoCodec.empty())
            startNoVideo++;
          if (e.audioEvent)
          {
            printf("  event audio: %s pt %d index %d lang '%s' channels %d config '%s'\n",
                   e.audioCodec.c_str(), e.audioPt, e.audioIndex, e.audioLang.c_str(),
                   e.audioChannels, e.audioConfig.c_str());
            return;
          }
          for (auto& t : e.audioTracks)
            printf("  audio track: index %d %s lang '%s' type %s channels %d\n", t.index,
                   t.codec.c_str(), t.lang.c_str(), t.type.c_str(), t.channels);
          printf("  event start (audio pt %d index %d lang '%s' ch %d cfg '%s' timeshift %d)\n",
                 e.audioPt, e.audioIndex, e.audioLang.c_str(), e.audioChannels,
                 e.audioConfig.c_str(), e.timeshift);
          printf("  event start: epoch %u channel %s profile '%s' video %s (passthrough %d "
                 "transcoded %d) audio %s (source %s transcoded %d)\n",
                 e.epoch, e.channel.c_str(), e.profile.c_str(),
                 e.videoCodec.empty() ? "none" : e.videoCodec.c_str(), e.videoPassthrough,
                 e.videoTranscoded, e.audioCodec.c_str(), e.audioSource.c_str(), e.audioTranscoded);
        });
    tr->SetStopCallback([](const std::string& r) { printf("  event stop: %s\n", r.c_str()); });
    tr->SetAudioSetCallback(
        [](const std::vector<AudioStream>& set)
        {
          g_setChanges++;
          printf("  AUDIO SET CHANGE #%d (stream change signalled to the player): %zu track(s)\n",
                 g_setChanges, set.size());
          for (auto& a : set)
            printf("    mid %-7s %-4s %dch %dHz lang '%s' type %s index %d title '%s'\n",
                   a.mid.c_str(), CodecName2(a.codec), a.channels, a.sampleRate, a.lang.c_str(),
                   a.type.c_str(), a.index, a.title.c_str());
        });
  };
  makeTransport();

  std::vector<std::string> chain{channel};
  chain.insert(chain.end(), tunes.begin(), tunes.end());
  Stats prev{};

  auto newPhase = [&](const std::string& name, uint32_t minEpoch = 0)
  {
    std::lock_guard<std::mutex> lk(g_mu);
    g_phases.push_back(Phase{name, WHEPTransport::NowUs(), 0, {}, {}, 0, -1, 0, 0, minEpoch, {}});
    return g_phases.back().startUs;
  };
  auto sleepFor = [](double s)
  {
    auto end = Clock::now() + std::chrono::milliseconds(static_cast<int>(s * 1000));
    std::this_thread::sleep_until(end);
  };
  // wait for the first video keyframe of the current phase (or audio-only / failure); returns
  // microseconds
  auto waitKey = [&](int timeoutMs, bool allowNoVideo, int nv) -> int64_t
  {
    int64_t end = WHEPTransport::NowUs() + int64_t(timeoutMs) * 1000;
    while (WHEPTransport::NowUs() < end)
    {
      {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_phases.back().v.firstKeyUs)
          return g_phases.back().v.firstKeyUs;
      }
      if (allowNoVideo && startNoVideo > nv)
        return -1;
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return 0;
  };
  auto report = [&](const std::string& what)
  {
    Stats st = tr->GetStats();
    Phase ph;
    {
      std::lock_guard<std::mutex> lk(g_mu);
      ph = g_phases.back();
    }
    VideoInfo vi = tr->GetVideoInfo();
    printf("== %s (epoch %u)\n", what.c_str(), tr->Epoch());
    if (vi.width)
      printf("  video: %s profile %d level %d, %dx%d, VPS %zu B SPS %zu B PPS %zu B\n",
             CodecName(vi.codec), vi.profileIdc, vi.levelIdc, vi.width, vi.height, vi.vps.size(),
             vi.sps.size(), vi.pps.size());
    Stats d = st;
    auto sub = [](StreamStats& a, const StreamStats& b)
    {
      a.rtpPackets -= b.rtpPackets;
      a.lost -= b.lost;
      a.nackSent -= b.nackSent;
      a.retransmitsReceived -= b.retransmitsReceived;
      a.reorderedRecovered -= b.reorderedRecovered;
      a.late -= b.late;
      a.droppedUnits -= b.droppedUnits;
      a.simDropped -= b.simDropped;
      a.simReordered -= b.simReordered;
      a.pliSent -= b.pliSent;
    };
    sub(d.video, prev.video);
    sub(d.audio, prev.audio);
    prev = st;
    double secs = std::max(
        0.001, double((ph.v.lastUs ? ph.v.lastUs : WHEPTransport::NowUs()) - ph.startUs) / 1e6);
    PrintStream("video", ph.v, ph.startUs, secs, d.video, CodecName(ph.v.codec));
    PrintStream("audio audio", ph.a, ph.startUs, secs, d.audio, CodecName2(ph.a.codec));
    for (auto& kv : ph.am)
      PrintStream(("audio " + kv.first).c_str(), kv.second, ph.startUs, secs, StreamStats(),
                  CodecName2(kv.second.codec));
    if (ph.v.firstDts != NOPTS && ph.a.firstDts != NOPTS)
      printf("  A/V: first video dts - first audio dts = %.1f ms\n",
             (ph.v.firstDts - ph.a.firstDts) / 90.0);
  };

  struct ZapRow
  {
    std::string ch;
    int prepared;
    double replyMs, keyMs;
    Codec codec;
    int w, h;
    uint64_t withPts, noPts, ptsBelowDts;
    bool reconnected;
  };
  std::vector<ZapRow> rows;

  auto prepareFor = [&](size_t idx)
  {
    if (!prepareNext)
      return;
    std::vector<std::string> n;
    for (size_t k = idx + 1; k < chain.size() && n.size() < 2; k++)
      if (chain[k] != chain[idx] && std::find(n.begin(), n.end(), chain[k]) == n.end())
        n.push_back(chain[k]);
    if (!n.empty())
    {
      tr->Prepare(n);
      printf("  prepare:");
      for (auto& c : n)
        printf(" %s", c.c_str());
      printf("\n");
    }
  };

  // ---- first channel
  std::string err;
  int64_t t00 = newPhase("open " + channel);
  if (!tr->Open(channel, err))
  {
    printf("OPEN FAILED: %s\n", err.c_str());
    return 1;
  }
  int64_t tHello = WHEPTransport::NowUs();
  printf("session: POST %.0f ms, connected +%.0f ms, control channel +%.0f ms, hello done +%.0f "
         "ms; auth: %s (ticket requests %d); video codec %s; pts-offset ext %s; accepted caps:",
         (tr->PostDoneUs() - tr->PostStartUs()) / 1000.0, (tr->ConnectedUs() - t00) / 1000.0,
         (tr->ControlOpenUs() - t00) / 1000.0, (tHello - t00) / 1000.0,
         tr->UsedTicket() ? "ticket" : "http", ticketCalls, CodecName(tr->SessionVideoCodec()),
         tr->PtsOffsetNegotiated() ? "negotiated" : "not offered by server");
  for (auto& c : tr->AcceptedCaps())
    printf(" %s", c.c_str());
  printf("\n");

  bool firstPrepared = false;
  double firstReply = 0;
  if (!cfg.channelPost)
  {
    int64_t ts = newPhase("tune " + channel);
    if (!tr->Tune(channel, "", err, 3000, &firstPrepared))
    {
      printf("TUNE FAILED: %s\n", err.c_str());
      tr->Close();
      return 1;
    }
    firstReply = (WHEPTransport::NowUs() - ts) / 1000.0;
    printf("tune %s: reply after %.0f ms (prepared %s)\n", channel.c_str(), firstReply,
           firstPrepared ? "yes" : "no");
  }
  {
    int64_t k = waitKey(8000, false, 0);
    std::lock_guard<std::mutex> lk(g_mu);
    Phase& ph = g_phases.back();
    rows.push_back({channel, cfg.channelPost ? -1 : firstPrepared, firstReply,
                    k > 0 ? (k - ph.startUs) / 1000.0 : -1, ph.v.codec, ph.width, ph.height,
                    ph.v.withPts, ph.v.noPts, ph.v.ptsBelowDts, false});
  }
  prepareFor(0);
  sleepFor(seconds <= 0 ? 1 : (tunes.empty() ? seconds : dwell));
  {
    std::lock_guard<std::mutex> lk(g_mu);
    ZapRow& r = rows.back();
    r.codec = g_phases.back().v.codec;
    r.w = g_phases.back().width;
    r.h = g_phases.back().height;
    r.withPts = g_phases.back().v.withPts;
    r.noPts = g_phases.back().v.noPts;
    r.ptsBelowDts = g_phases.back().v.ptsBelowDts;
  }
  report("channel " + channel);

  std::string curCh = channel;
  auto tsStatus = [&](const char* what)
  {
    TimeshiftInfo ti = tr->GetTimeshift();
    printf("  [ts] %s: available %d valid %d begin %.1f s pos %.1f s end %.1f s (buffer %.1f s, "
           "pos behind end %.1f s) shift %" PRId64 " ms speed %d%% | last dts %.3f s\n",
           what, ti.available, ti.valid, ti.beginTicks / 90000.0, ti.posTicks / 90000.0,
           ti.endTicks / 90000.0, (ti.endTicks - ti.beginTicks) / 90000.0,
           (ti.endTicks - ti.posTicks) / 90000.0, ti.shiftMs, ti.speed,
           g_lastDtsAny == NOPTS ? -1.0 : g_lastDtsAny / 90000.0);
  };
  if (!steps.empty())
  {
    size_t p0 = 0;
    while (p0 <= steps.size())
    {
      size_t e = steps.find(',', p0);
      std::string st = steps.substr(p0, e == std::string::npos ? std::string::npos : e - p0);
      p0 = e == std::string::npos ? steps.size() + 1 : e + 1;
      std::string cmd = st.substr(0, st.find(':')),
                  arg = st.find(':') == std::string::npos ? "" : st.substr(st.find(':') + 1);
      std::string er;
      printf("step %s\n", st.c_str());
      Trace("M step %s", st.c_str());
      if (cmd == "wait")
        sleepFor(atof(arg.c_str()));
      else if (cmd == "status")
        tsStatus("status");
      else if (cmd == "pause")
      {
        tsStatus("before pause");
        bool ok = tr->Pause(er);
        printf("  pause: %s %s\n", ok ? "ok" : "FAILED", er.c_str());
        uint64_t n0;
        {
          std::lock_guard<std::mutex> lk(g_mu);
          n0 = g_phases.back().v.packets;
        }
        sleepFor(atof(arg.c_str()) / 2);
        tsStatus("paused");
        sleepFor(atof(arg.c_str()) / 2);
        uint64_t n1;
        {
          std::lock_guard<std::mutex> lk(g_mu);
          n1 = g_phases.back().v.packets;
        }
        printf("  video frames delivered while paused: %" PRIu64 "\n", n1 - n0);
      }
      else if (cmd == "resume")
      {
        int64_t before = g_lastDtsAny;
        bool ok = tr->SetSpeed(100, er);
        printf("  resume: %s %s\n", ok ? "ok" : "FAILED", er.c_str());
        sleepFor(1.5);
        printf("  dts before resume %.3f s, now %.3f s\n", before / 90000.0,
               g_lastDtsAny / 90000.0);
        tsStatus("after resume");
      }
      else if (cmd == "speed")
      {
        bool ok = tr->SetSpeed(atoi(arg.c_str()), er);
        printf("  speed %s: %s %s\n", arg.c_str(), ok ? "ok" : "FAILED", er.c_str());
        sleepFor(2);
        tsStatus("after speed");
      }
      else if (cmd == "seek" || cmd == "seekabs")
      {
        TimeshiftInfo ti = tr->GetTimeshift();
        int64_t target = cmd == "seek" ? ti.posTicks + int64_t(atof(arg.c_str()) * 90000)
                                       : int64_t(atof(arg.c_str()) * 90000);
        int64_t landed = 0;
        int64_t t0 = WHEPTransport::NowUs();
        bool ok = tr->SeekTicks(target, landed, er);
        printf(
            "  seek from %.2f s to %.2f s: %s %s -> landed at %.2f s (error %.0f ms) in %.0f ms\n",
            ti.posTicks / 90000.0, target / 90000.0, ok ? "ok" : "FAILED", er.c_str(),
            landed / 90000.0, (landed - target) / 90.0, (WHEPTransport::NowUs() - t0) / 1000.0);
        sleepFor(1.5);
        tsStatus("after seek");
      }
      else if (cmd == "live")
      {
        int64_t t0 = WHEPTransport::NowUs();
        bool ok = tr->Live(er);
        printf("  live: %s %s in %.0f ms\n", ok ? "ok" : "FAILED", er.c_str(),
               (WHEPTransport::NowUs() - t0) / 1000.0);
        sleepFor(2);
        tsStatus("after live");
      }
      else if (cmd == "audio")
      {
        bool ok = tr->SetAudioTrack(atoi(arg.c_str()), er);
        printf("  audio track %s: %s %s\n", arg.c_str(), ok ? "ok" : "FAILED", er.c_str());
        sleepFor(2);
      }
      else if (cmd == "tstune")
      {
        // like the addon's pause on a prepared subscription: tune the current channel again with a
        // timeshift buffer
        bool prep = false;
        int64_t t0 = WHEPTransport::NowUs();
        int64_t lastBefore = g_lastDtsAny;
        newPhase("tstune " + curCh, 0);
        bool same = false;
        bool ok = tr->Tune(curCh, "", er, 3000, &prep, true, &same);
        if (ok && !same)
        {
          std::lock_guard<std::mutex> lk(g_mu);
          g_phases.back().minEpoch = tr->Epoch();
        }
        printf("  tstune: %s\n",
               same ? "same epoch (the server kept the subscription)" : "new subscription");
        int i = 0;
        for (; i < 40 && !tr->GetTimeshift().valid; i++)
          std::this_thread::sleep_for(std::chrono::milliseconds(100));
        printf("  tstune %s: %s %s; timeshift valid after %.0f ms; dts before %.3f s, now %.3f s\n",
               curCh.c_str(), ok ? "ok" : "FAILED", er.c_str(),
               (WHEPTransport::NowUs() - t0) / 1000.0, lastBefore / 90000.0,
               g_lastDtsAny / 90000.0);
        tsStatus("after tstune");
      }
      else if (cmd == "tune")
      {
        curCh = arg;
        bool prep = false;
        newPhase("tune " + arg, tr->Epoch() + 1);
        bool ok = tr->Tune(arg, "", er, 3000, &prep);
        printf("  tune %s: %s %s (prepared %d)\n", arg.c_str(), ok ? "ok" : "FAILED", er.c_str(),
               prep);
        sleepFor(dwell);
        report("tune " + arg);
      }
    }
    report("after steps");
  }

  for (size_t i = 0; i < tunes.size(); i++)
  {
    const std::string& ch = tunes[i];
    int64_t ts = newPhase("tune " + ch, tr->Epoch() + 1);
    bool prepared = false, reconnected = false;
    int nvBefore = startNoVideo;
    if (!tr->Tune(ch, "", err, 3000, &prepared))
      printf("TUNE %s FAILED: %s\n", ch.c_str(), err.c_str());
    double replyMs = (WHEPTransport::NowUs() - ts) / 1000.0;
    printf("tune %s: reply after %.0f ms (prepared %s)\n", ch.c_str(), replyMs,
           prepared ? "yes" : "no");
    int64_t k = waitKey(6000, reconnect && tr->SessionVideoCodec() == Codec::H265, nvBefore);
    if (k < 0)
    {
      // H.265 session, the channel is not HEVC: the server sends no video. New session (the first
      // channel of the POST decides the codec).
      printf("  session is H265 but %s has no H265 video: new session (POST /whep/channel/%s)\n",
             ch.c_str(), ch.c_str());
      int64_t tr0 = WHEPTransport::NowUs();
      tr->Close();
      makeTransport();
      prev = Stats{};
      ts = newPhase("reconnect " + ch);
      Config c2 = cfg;
      c2.channelPost = true;
      if (!tr->Open(ch, err))
      {
        printf("RECONNECT FAILED: %s\n", err.c_str());
        return 1;
      }
      reconnected = true;
      prepared = false;
      k = waitKey(6000, false, 0);
      replyMs = (WHEPTransport::NowUs() - tr0) / 1000.0;
      printf("  reconnect: session up after %.0f ms, codec %s\n",
             (WHEPTransport::NowUs() - tr0) / 1000.0, CodecName(tr->SessionVideoCodec()));
    }
    {
      std::lock_guard<std::mutex> lk(g_mu);
      Phase& ph = g_phases.back();
      rows.push_back({ch, prepared, replyMs, k > 0 ? (k - ts) / 1000.0 : -1, ph.v.codec, ph.width,
                      ph.height, 0, 0, 0, reconnected});
    }
    prepareFor(i + 1);
    sleepFor(dwell);
    {
      std::lock_guard<std::mutex> lk(g_mu);
      ZapRow& r = rows.back();
      Phase& ph = g_phases.back();
      r.codec = ph.v.codec;
      r.w = ph.width;
      r.h = ph.height;
      r.withPts = ph.v.withPts;
      r.noPts = ph.v.noPts;
      r.ptsBelowDts = ph.v.ptsBelowDts;
    }
    report("tune " + ch);
  }
  if (rows.size() > 1 || prepareNext)
  {
    printf("\nZAP SUMMARY (prepare-next %s, auth %s)\n", prepareNext ? "on" : "off",
           tr->UsedTicket() ? "ticket" : "http");
    printf("  %-6s %-9s %-10s %-14s %-6s %-10s %-22s %s\n", "chan", "prepared", "reply(ms)",
           "keyframe(ms)", "codec", "size", "pts present/absent", "pts<dts");
    for (auto& r : rows)
      printf("  %-6s %-9s %-10.0f %-14.0f %-6s %dx%-5d %" PRIu64 "/%-18" PRIu64 " %" PRIu64 "%s\n",
             r.ch.c_str(), r.prepared < 0 ? "n/a" : (r.prepared ? "yes" : "no"), r.replyMs, r.keyMs,
             CodecName(r.codec), r.w, r.h, r.withPts, r.noPts, r.ptsBelowDts,
             r.reconnected ? "  (reconnected: time incl. new session)" : "");
  }
  int64_t tc = WHEPTransport::NowUs();
  if (g_trace)
  {
    Trace("M end");
    fclose(g_trace);
    g_trace = nullptr;
  }
  for (auto& kv : g_dumpAm)
  {
    if (kv.second.first)
      fclose(kv.second.first);
    if (kv.second.second)
      fclose(kv.second.second);
  }
  g_dumpAm.clear();
  for (auto& kv : g_mids)
    printf("AUDIO TRACK %s: %s %dch, %" PRIu64 " units, dts backwards %" PRIu64
           ", largest wall gap between units %.0f ms (burst delivery), %d media-time gaps > 100 "
           "ms, first unit +%.0f ms\n",
           kv.first.c_str(), CodecName2(kv.second.codec), kv.second.channels, kv.second.packets,
           kv.second.dtsBackwards, kv.second.maxGapUs / 1000.0, kv.second.bigGaps,
           (kv.second.firstUs - t00) / 1000.0);
  printf("AUDIO SET CHANGES signalled: %d\n", g_setChanges);
  if (g_dumpV)
  {
    fclose(g_dumpV);
    fclose(g_dumpVIdx);
  }
  g_dumpV = nullptr;
  tr->Close();
  printf("close (stop + DELETE + teardown): %.0f ms; last DELETE via %s\n",
         (WHEPTransport::NowUs() - tc) / 1000.0, tr->UsedTicket() ? "ticket" : "http auth");
  return 0;
}
