#ifndef _WS_TLS_VERIFY_H_
#define _WS_TLS_VERIFY_H_

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#endif

#include <openssl/crypto.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <string>

namespace minirtc {

inline bool ConfigureHardenedTlsContext(SSL_CTX* ssl_ctx) {
  if (!ssl_ctx) {
    return false;
  }
  if (SSL_CTX_set_min_proto_version(ssl_ctx, TLS1_2_VERSION) != 1) {
    return false;
  }
  SSL_CTX_set_options(ssl_ctx, SSL_OP_NO_SSLv2 | SSL_OP_NO_SSLv3 |
                                   SSL_OP_NO_TLSv1 | SSL_OP_NO_TLSv1_1);
#ifdef SSL_OP_NO_RENEGOTIATION
  SSL_CTX_set_options(ssl_ctx, SSL_OP_NO_RENEGOTIATION);
#endif
  return true;
}

inline std::string ExtractTlsHostFromUri(const std::string& uri) {
  if (uri.empty()) {
    return {};
  }
  for (unsigned char ch : uri) {
    if (ch <= 0x20u || ch == 0x7fu) {
      return {};
    }
  }

  size_t start = uri.find("://");
  start = (start == std::string::npos) ? 0 : start + 3;
  const size_t end = uri.find_first_of("/?#", start);
  std::string authority = (end == std::string::npos)
                              ? uri.substr(start)
                              : uri.substr(start, end - start);
  const size_t at = authority.rfind('@');
  if (at != std::string::npos) {
    authority = authority.substr(at + 1);
  }
  if (authority.empty()) {
    return {};
  }

  std::string host;
  if (authority.front() == '[') {
    const size_t close_bracket = authority.find(']');
    if (close_bracket == std::string::npos || close_bracket <= 1) {
      return {};
    }
    host = authority.substr(1, close_bracket - 1);
    if (close_bracket + 1 < authority.size()) {
      if (authority[close_bracket + 1] != ':' ||
          close_bracket + 2 >= authority.size()) {
        return {};
      }
      for (size_t i = close_bracket + 2; i < authority.size(); ++i) {
        if (authority[i] < '0' || authority[i] > '9') {
          return {};
        }
      }
    }
  } else {
    const size_t first_colon = authority.find(':');
    const size_t last_colon = authority.rfind(':');
    if (first_colon != std::string::npos && first_colon == last_colon) {
      host = authority.substr(0, first_colon);
      if (first_colon + 1 >= authority.size()) {
        return {};
      }
      for (size_t i = first_colon + 1; i < authority.size(); ++i) {
        if (authority[i] < '0' || authority[i] > '9') {
          return {};
        }
      }
    } else {
      // Bare IPv6 literal without brackets or plain hostname without port.
      host = authority;
    }
  }

  if (host.empty() || host.find('[') != std::string::npos ||
      host.find(']') != std::string::npos ||
      host.find('%') != std::string::npos) {
    return {};
  }
  return host;
}

inline std::string ExtractSslExpectedPeerUri(SSL* ssl,
                                             const char* scheme = "turns") {
  if (!ssl || !scheme || !*scheme) {
    return {};
  }
  std::string host;
  if (const char* sni = SSL_get_servername(ssl, TLSEXT_NAMETYPE_host_name);
      sni && *sni) {
    host = sni;
  } else if (X509_VERIFY_PARAM* param = SSL_get0_param(ssl)) {
    // RFC 6066 omits SNI for IP literals; libnice configures IP-literal TURNS
    // peer verification via X509_VERIFY_PARAM_set1_ip_asc instead.
    if (char* ip = X509_VERIFY_PARAM_get1_ip_asc(param)) {
      host = ip;
      OPENSSL_free(ip);
      // OpenSSL formats IPv6 without :: compression; normalize to RFC 5952.
      in6_addr v6{};
      char canon[INET6_ADDRSTRLEN] = {};
      if (host.find(':') != std::string::npos &&
          inet_pton(AF_INET6, host.c_str(), &v6) == 1 &&
          inet_ntop(AF_INET6, &v6, canon, sizeof(canon)) != nullptr) {
        host = canon;
      }
    }
  }
  if (host.empty()) {
    return {};
  }
  if (host.find(':') != std::string::npos && host.front() != '[') {
    return std::string(scheme) + "://[" + host + "]";
  }
  return std::string(scheme) + "://" + host;
}

inline bool IsTlsIpLiteral(const std::string& host) {
  if (host.empty()) {
    return false;
  }
  in_addr v4{};
  if (inet_pton(AF_INET, host.c_str(), &v4) == 1) {
    return true;
  }
  in6_addr v6{};
  return inet_pton(AF_INET6, host.c_str(), &v6) == 1;
}

inline bool VerifyTlsLeafCertificateHost(X509* cert, const std::string& host,
                                         int* out_error = nullptr) {
  if (!cert || host.empty()) {
    if (out_error) {
      *out_error = X509_V_ERR_HOSTNAME_MISMATCH;
    }
    return false;
  }
  if (IsTlsIpLiteral(host)) {
    if (X509_check_ip_asc(cert, host.c_str(), 0) == 1) {
      return true;
    }
    if (out_error) {
#ifdef X509_V_ERR_IP_ADDRESS_MISMATCH
      *out_error = X509_V_ERR_IP_ADDRESS_MISMATCH;
#else
      *out_error = X509_V_ERR_HOSTNAME_MISMATCH;
#endif
    }
    return false;
  }
  if (X509_check_host(cert, host.c_str(), host.size(), 0, nullptr) == 1) {
    return true;
  }
  if (out_error) {
    *out_error = X509_V_ERR_HOSTNAME_MISMATCH;
  }
  return false;
}

inline bool VerifyTlsStoreContextHost(X509_STORE_CTX* store_ctx,
                                      const std::string& uri) {
  if (!store_ctx) {
    return false;
  }
  // Only the leaf certificate (depth 0) carries the peer's DNS/IP identity.
  if (X509_STORE_CTX_get_error_depth(store_ctx) > 0) {
    return true;
  }
  const std::string host = ExtractTlsHostFromUri(uri);
  X509* cert = X509_STORE_CTX_get_current_cert(store_ctx);
  int verify_err = X509_V_ERR_HOSTNAME_MISMATCH;
  if (!VerifyTlsLeafCertificateHost(cert, host, &verify_err)) {
    X509_STORE_CTX_set_error(store_ctx, verify_err);
    return false;
  }
  return true;
}

}  // namespace minirtc

#endif  // _WS_TLS_VERIFY_H_
