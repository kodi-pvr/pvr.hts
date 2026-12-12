// Host test of TCPSocket (the HTSP connection's socket, incl. TLS): connects, sends an HTSP "hello"
// and prints the server name of the reply. Exit code 0: reply received, 1: TCP / TLS failure
// (reason printed), 2: protocol error.
// With --starttls the HTSP STARTTLS flow of the addon (tvheadend#2408) runs: hello, startTLS if
// offered, TLS handshake, hello.
// usage: htsp-tls-test host port [--starttls] [--require] [--fingerprint SHA256] [--ca-file PEM]
//   [--no-verify] [--ca-bundle PEM]
#include "TCPSocket.h"

#include <arpa/inet.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

using tvheadend::utilities::TCPSocket;
using tvheadend::utilities::TlsConfig;

static void Put(std::string& o, int type, const std::string& k, const std::string& v)
{
  o.push_back(static_cast<char>(type));
  o.push_back(static_cast<char>(k.size()));
  uint32_t l = htonl(static_cast<uint32_t>(v.size()));
  o.append(reinterpret_cast<char*>(&l), 4);
  o += k;
  o += v;
}

int main(int argc, char** argv)
{
  if (argc < 3)
  {
    fprintf(stderr,
            "usage: %s host port [--starttls] [--require] [--fingerprint SHA256] [--ca-file PEM] "
            "[--no-verify] [--ca-bundle PEM]\n",
            argv[0]);
    return 2;
  }
  TlsConfig tls;
  bool starttls = false, require = false;
  for (int i = 3; i < argc; i++)
  {
    std::string a = argv[i];
    if (a == "--starttls")
      starttls = true;
    else if (a == "--require")
      require = true;
    else if (a == "--fingerprint" && i + 1 < argc)
      tls.fingerprint = argv[++i];
    else if (a == "--no-verify")
      tls.verify = false;
    else if (a == "--ca-file" && i + 1 < argc)
      tls.trustedPem = argv[++i];
    else if (a == "--ca-bundle" && i + 1 < argc)
      tls.caBundle = argv[++i];
  }
  TCPSocket sock(argv[1], static_cast<uint16_t>(atoi(argv[2])), tls);
  if (!sock.Open(5000))
  {
    printf("FAIL %s: %s\n", sock.IsTlsError() ? "tls" : "connect", sock.GetLastError().c_str());
    return 1;
  }
  auto Exchange = [&](const std::string& method, bool hello, std::string& r) -> bool
  {
    std::string body;
    Put(body, 3, "method", method);
    if (hello)
    {
      Put(body, 3, "clientname", "htsp-tls-test");
      Put(body, 2, "htspversion", std::string("\x25", 1)); // 37
    }
    Put(body, 1, "", "");
    std::string msg;
    uint32_t l = htonl(static_cast<uint32_t>(body.size()));
    msg.append(reinterpret_cast<char*>(&l), 4);
    msg += body;
    if (sock.Write(msg.data(), static_cast<int64_t>(msg.size())) !=
        static_cast<int64_t>(msg.size()))
      return false;
    uint8_t lb[4];
    if (sock.Read(lb, 4, 5000) != 4)
      return false;
    size_t n = (size_t(lb[0]) << 24) | (size_t(lb[1]) << 16) | (size_t(lb[2]) << 8) | lb[3];
    r.assign(n, '\0');
    size_t got = 0;
    while (got < n)
    {
      int64_t k = sock.Read(&r[got], static_cast<int64_t>(n - got), 5000);
      if (k <= 0)
        break;
      got += static_cast<size_t>(k);
    }
    return got == n;
  };
  std::string r;
  if (starttls)
  {
    if (!Exchange("hello", true, r))
    {
      printf("FAIL hello\n");
      return 2;
    }
    const bool offered =
        r.find("tlsoptional") != std::string::npos || r.find("tlsrequired") != std::string::npos;
    if (!offered)
    {
      if (require)
      {
        printf("FAIL tls: encryption required, but the server does not offer it\n");
        return 1;
      }
      printf("NOTE server does not offer encryption, plain\n");
      starttls = false;
    }
    else
    {
      if (!Exchange("startTLS", false, r) || r.find("error") != std::string::npos)
      {
        printf("FAIL startTLS refused\n");
        return 2;
      }
      if (!sock.StartTls(5000))
      {
        printf("FAIL tls: %s\n", sock.GetLastError().c_str());
        return 1;
      }
      printf("TLS fingerprint %s\n", sock.GetPeerFingerprint().c_str());
    }
  }
  if (!Exchange("hello", true, r))
  {
    printf("FAIL reply\n");
    return 2;
  }
  size_t got = r.size(), n = r.size();
  const size_t p = r.find("servername");
  if (got != n || p == std::string::npos)
  {
    printf("FAIL reply (%zu/%zu bytes)\n", got, n);
    return 2;
  }
  // field: type(1) namelen(1) datalen(4) name data
  uint32_t dl = ntohl(*reinterpret_cast<uint32_t*>(&r[p - 4]));
  printf("OK servername=%s (%s)\n", r.substr(p + 10, dl).c_str(), sock.IsTls() ? "TLS" : "plain");
  sock.Shutdown();
  sock.Close();
  return 0;
}
