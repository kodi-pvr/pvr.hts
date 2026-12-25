/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#ifdef HTS_ENABLE_WHEP

#include "WHEPTransport.h"

namespace tvheadend
{
/// whep::HttpFn over Kodi's VFS (libcurl: Kodi's CA bundle, proxy, redirects) for the https:// WHEP
/// signalling
bool KodiHttp(const whep::HttpRequest& rq, whep::HttpResponse& rs, std::string& error);
} // namespace tvheadend

#endif // HTS_ENABLE_WHEP
