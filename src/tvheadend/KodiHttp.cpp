/*
 *  The HTTP client of the WHEP signalling over https:// (Kodi's VFS: libcurl with Kodi's CA bundle,
 *  proxy and network settings, redirects), the same as inputstream.whep uses. Plain http:// stays
 *  on the transport's own client.
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "KodiHttp.h"

#include <algorithm>
#include <cstdlib>
#include <kodi/Filesystem.h>

namespace tvheadend
{
namespace
{
std::string Base64Encode(const std::string& in)
{
  static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string o;
  size_t i = 0;
  for (; i + 2 < in.size(); i += 3)
  {
    uint32_t v = (uint8_t(in[i]) << 16) | (uint8_t(in[i + 1]) << 8) | uint8_t(in[i + 2]);
    o += tbl[v >> 18];
    o += tbl[(v >> 12) & 63];
    o += tbl[(v >> 6) & 63];
    o += tbl[v & 63];
  }
  if (i + 1 == in.size())
  {
    uint32_t v = uint8_t(in[i]) << 16;
    o += tbl[v >> 18];
    o += tbl[(v >> 12) & 63];
    o += "==";
  }
  else if (i + 2 == in.size())
  {
    uint32_t v = (uint8_t(in[i]) << 16) | (uint8_t(in[i + 1]) << 8);
    o += tbl[v >> 18];
    o += tbl[(v >> 12) & 63];
    o += tbl[(v >> 6) & 63];
    o += '=';
  }
  return o;
}

} // namespace

// The WHEP signalling over Kodi's own HTTP stack (libcurl behind kodi::vfs::CFile): Kodi's CA
// bundle, proxy and network settings, redirects (307 keeps method and body). Options as in Kodi's
// CurlFile: "postdata" (base64), "customrequest", request headers, "failonerror=false" (a 4xx / 5xx
// answer is a response, not an open error).
bool KodiHttp(const whep::HttpRequest& rq, whep::HttpResponse& rs, std::string& error)
{
  kodi::vfs::CFile f;
  if (!f.CURLCreate(rq.url))
  {
    error = "cannot create the HTTP request";
    return false;
  }
  f.CURLAddOption(ADDON_CURL_OPTION_PROTOCOL, "failonerror", "false");
  f.CURLAddOption(ADDON_CURL_OPTION_PROTOCOL, "seekable", "0");
  // redirects are followed by the transport (same-origin rule for the credentials), not by libcurl
  f.CURLAddOption(ADDON_CURL_OPTION_PROTOCOL, "redirect-limit", rq.followRedirects ? "5" : "0");
  f.CURLAddOption(ADDON_CURL_OPTION_PROTOCOL, "connection-timeout",
                  std::to_string(std::max(1, rq.timeoutMs / 1000)));
  if (!rq.verifyTls)
    f.CURLAddOption(ADDON_CURL_OPTION_PROTOCOL, "verifypeer", "false");
  if (rq.method != "POST" && rq.method != "GET")
    f.CURLAddOption(ADDON_CURL_OPTION_PROTOCOL, "customrequest", rq.method);
  if (!rq.body.empty())
    f.CURLAddOption(ADDON_CURL_OPTION_PROTOCOL, "postdata", Base64Encode(rq.body));
  else if (rq.method == "POST")
    f.CURLAddOption(ADDON_CURL_OPTION_PROTOCOL, "postdata", "");
  if (!rq.contentType.empty())
    f.CURLAddOption(ADDON_CURL_OPTION_HEADER, "Content-Type", rq.contentType);
  f.CURLAddOption(ADDON_CURL_OPTION_HEADER, "Accept", "application/sdp, */*");
  for (const auto& h : rq.headers)
    f.CURLAddOption(ADDON_CURL_OPTION_HEADER, h.first, h.second);
  if (!f.CURLOpen(ADDON_READ_NO_CACHE))
  {
    error = "HTTP request failed (" + rq.method + ", see the Kodi log)";
    return false;
  }
  const auto proto = f.GetPropertyValues(ADDON_FILE_PROPERTY_RESPONSE_PROTOCOL, "");
  rs.status = 0;
  if (!proto.empty())
  {
    size_t sp = proto[0].find(' ');
    if (sp != std::string::npos)
      rs.status = std::atoi(proto[0].c_str() + sp + 1);
  }
  for (const char* name : {"Location", "Link", "ETag", "Accept-Patch", "Content-Type"})
  {
    std::string joined;
    for (const auto& v : f.GetPropertyValues(ADDON_FILE_PROPERTY_RESPONSE_HEADER, name))
      joined += (joined.empty() ? "" : ", ") + v;
    if (!joined.empty())
    {
      std::string key = name;
      std::transform(key.begin(), key.end(), key.begin(),
                     [](unsigned char c) { return std::tolower(c); });
      rs.headers[key] = joined;
    }
  }
  const auto eff = f.GetPropertyValues(ADDON_FILE_PROPERTY_EFFECTIVE_URL, "");
  if (!eff.empty())
    rs.effectiveUrl = eff[0];
  char buf[4096];
  int64_t n;
  while ((n = f.Read(buf, sizeof(buf))) > 0 && rs.body.size() < (1u << 20))
    rs.body.append(buf, static_cast<size_t>(n));
  return true;
}

} // namespace tvheadend
