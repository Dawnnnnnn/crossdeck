#include "updater/update_core.h"

#include "network/https_request.h"

#include <algorithm>
#include <chrono>
#include <deque>
#include <fstream>
#include <map>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>

namespace crossdesk::updater {
namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
constexpr std::uint64_t kMiB = 1024 * 1024;
constexpr auto kTimeout = std::chrono::seconds(30min);
constexpr long kAutoFallbackConnectTimeoutSeconds = 5L;
constexpr long kDefaultLowSpeedTimeSeconds = 30L;
constexpr long kAutoFallbackLowSpeedTimeSeconds = 15L;
constexpr unsigned kMaxRetries = 2;
constexpr auto kPoll = 100ms;

// Compare whole two-second windows, including bytes from unfinished ranges.
// Once a probe loses throughput, stay at the last useful concurrency.
struct Concurrency {
  DownloadConcurrencyPolicy policy;
  std::size_t limit;
  Clock::time_point since = Clock::now();
  std::uint64_t previous_bytes = 0;
  double baseline = 0;
  bool settled = false;

  explicit Concurrency(UpdateMirror active_mirror)
      : policy(DownloadConcurrencyForMirror(active_mirror)),
        limit(policy.initial_limit),
        settled(!policy.allow_probing) {}

  void Observe(Clock::time_point now, std::uint64_t bytes, std::uint64_t remaining) {
    if (settled || now - since < 2s) return;
    const double rate =
        (bytes - previous_bytes) / std::chrono::duration<double>(now - since).count();
    previous_bytes = bytes;
    since = now;
    if (baseline > 0 && rate < baseline * 1.10) {
      limit = limit > policy.probe_step ? limit - policy.probe_step : 1;
      settled = true;
      return;
    }
    if (limit >= policy.max_limit || (baseline > 0 && rate <= baseline * 1.20) ||
        remaining < rate * 3) {
      settled = true;
      return;
    }
    if (limit == policy.initial_limit && rate < 1.6 * kMiB) return;
    baseline = rate;
    limit = std::min(policy.max_limit, limit + policy.probe_step);
  }
};

struct Part {
  std::uint64_t offset, length;
  unsigned retries = 0;
};

bool AllowedEffectiveUrl(CURL* handle, UpdateMirror active_mirror) {
  char* raw = nullptr;
  if (curl_easy_getinfo(handle, CURLINFO_EFFECTIVE_URL, &raw) != CURLE_OK || !raw) return false;
  return IsAllowedDownloadUrlForMirror(raw, active_mirror);
}

bool AllowedRedirectTarget(std::string_view target, UpdateMirror active_mirror) {
  return IsAllowedDownloadRedirectForMirror(target, active_mirror);
}

struct Transfer {
  HttpsRequest request;
  UpdateMirror active_mirror;
  Part part;
  std::ofstream& output;
  const std::atomic<bool>& cancel;
  std::string expected_range;
  std::uint64_t received = 0;
  bool range_verified = false;
  bool disallowed_redirect = false;
  bool invalid_content_range = false;

  static size_t Header(char* data, size_t size, size_t count, void* context) {
    auto& t = *static_cast<Transfer*>(context);
    const size_t length = size * count;
    std::string_view line(data, length);
    if (line.substr(0, 5) == "HTTP/") {
      t.range_verified = false;
      t.invalid_content_range = false;
    }
    constexpr std::string_view location_name = "Location:";
    if (length >= location_name.size() &&
        curl_strnequal(data, location_name.data(), location_name.size())) {
      long status = 0;
      curl_easy_getinfo(t.request.get(), CURLINFO_RESPONSE_CODE, &status);
      if (status >= 300 && status < 400) {
        auto value = line.substr(location_name.size());
        const auto start = value.find_first_not_of(" \t");
        const auto end = value.find_last_not_of(" \t\r\n");
        if (start == value.npos || end == value.npos ||
            !AllowedRedirectTarget(value.substr(start, end - start + 1), t.active_mirror)) {
          t.disallowed_redirect = true;
          return 0;
        }
      }
    }
    constexpr std::string_view name = "Content-Range:";
    if (!t.expected_range.empty() && length >= name.size() &&
        curl_strnequal(data, name.data(), name.size())) {
      line.remove_prefix(name.size());
      const auto start = line.find_first_not_of(" \t");
      const auto end = line.find_last_not_of(" \t\r\n");
      if (start == line.npos || end == line.npos || t.range_verified ||
          end - start + 1 != t.expected_range.size() ||
          !curl_strnequal(line.data() + start, t.expected_range.c_str(),
                          t.expected_range.size())) {
        t.invalid_content_range = true;
        return 0;
      }
      t.range_verified = true;
    }
    return length;
  }

  static size_t Write(char* data, size_t size, size_t count, void* context) {
    auto& t = *static_cast<Transfer*>(context);
    const size_t length = size * count;
    long status = 0;
    curl_easy_getinfo(t.request.get(), CURLINFO_RESPONSE_CODE, &status);
    if (t.cancel || t.disallowed_redirect || length > t.part.length - t.received ||
        !AllowedEffectiveUrl(t.request.get(), t.active_mirror))
      return 0;
    if (t.expected_range.empty()) {
      if (status != 200) return 0;
    } else if (status != 206 || !t.range_verified) {
      t.invalid_content_range = true;
      return 0;
    }
    // All callbacks run on the download worker, so seeks and writes cannot race.
    try {
      t.output.seekp(static_cast<std::streamoff>(t.part.offset + t.received));
      t.output.write(data, static_cast<std::streamsize>(length));
      if (!t.output) return 0;
    } catch (...) {
      return 0;
    }
    t.received += length;
    return length;
  }
};

void Check(CURLMcode code) {
  if (code != CURLM_OK) throw std::runtime_error(curl_multi_strerror(code));
}

bool Transient(CURLcode code, long status) {
  return status == 429 || status == 408 || (status >= 500 && status <= 599) ||
         code == CURLE_OPERATION_TIMEDOUT || code == CURLE_PARTIAL_FILE ||
         code == CURLE_COULDNT_RESOLVE_HOST || code == CURLE_COULDNT_RESOLVE_PROXY ||
         code == CURLE_GOT_NOTHING || code == CURLE_RECV_ERROR || code == CURLE_SEND_ERROR ||
         code == CURLE_COULDNT_CONNECT;
}

void WaitCancelable(std::chrono::seconds delay, const std::atomic<bool>& cancel,
                    Clock::time_point deadline) {
  const auto target = std::min(Clock::now() + delay, deadline);
  while (Clock::now() < target) {
    if (cancel) throw std::runtime_error("Update cancelled");
    std::this_thread::sleep_for(kPoll);
  }
}

// The multi handle owns a shared connection pool. Detach every easy handle
// before releasing it, including on cancellation and fallback to a plain GET.
class Download {
 public:
  Download(const Artifact& artifact, std::string request_url, UpdateMirror active_mirror,
           bool has_fallback, const HttpProxyRoute& proxy, std::atomic<int>& progress,
           const std::atomic<bool>& cancel, Clock::time_point deadline)
      : artifact_(artifact),
        request_url_(std::move(request_url)),
        active_mirror_(active_mirror),
        has_fallback_(has_fallback),
        proxy_(proxy),
        progress_(progress),
        cancel_(cancel),
        deadline_(deadline),
        concurrency_(active_mirror) {
    if (!multi_) throw std::runtime_error("Cannot initialize update download");
  }

  ~Download() {
    for (const auto& entry : active_) curl_multi_remove_handle(multi_.get(), entry.first);
  }

  bool throttled_on_range() const { return throttled_on_range_; }
  std::chrono::seconds range_retry_after() const { return range_retry_after_; }

  bool Run(const fs::path& destination, bool ranges) {
    file_.open(destination, std::ios::binary | std::ios::trunc);
    if (!file_) throw std::runtime_error("Cannot create update download");
    const auto chunk = ranges ? kMiB : artifact_.size;
    for (std::uint64_t pos = 0; pos < artifact_.size; pos += chunk)
      pending_.push_back({pos, std::min(chunk, artifact_.size - pos)});

    // Probe with the first real part. Start its peers as soon as the first
    // bytes confirm range support, without downloading multiple full bodies.
    bool confirmed = false;
    while (!pending_.empty() || !active_.empty()) {
      const auto now = Clock::now();
      if (cancel_) throw std::runtime_error("Update cancelled");
      if (now >= deadline_) throw TransientDownloadError("Update download timed out");
      const auto limit = confirmed ? concurrency_.limit : 1;
      while (!pending_.empty() && active_.size() < limit && now >= resume_) {
        throttled_ = false;
        Start(pending_.front(), ranges);
        pending_.pop_front();
      }
      if (active_.empty()) {
        std::this_thread::sleep_for(kPoll);
        continue;
      }
      int running = 0;
      Check(curl_multi_perform(multi_.get(), &running));
      int queued = 0;
      while (auto* msg = curl_multi_info_read(multi_.get(), &queued)) {
        if (msg->msg == CURLMSG_DONE && !Finish(msg->easy_handle, msg->data.result, ranges))
          return false;
      }
      auto bytes = completed_;
      for (const auto& entry : active_) bytes += entry.second.received;
      // Retried parts must not move the progress bar backwards. Only the
      // final size and hash check can publish 100%.
      const int percent = static_cast<int>(bytes * 100 / artifact_.size);
      if (percent > progress_) progress_ = std::min(percent, 99);
      if (ranges && bytes) {
        confirmed = true;
        concurrency_.Observe(Clock::now(), bytes, artifact_.size - bytes);
      }
      if (!pending_.empty() && active_.size() < concurrency_.limit && confirmed &&
          Clock::now() >= resume_)
        continue;
      if (!active_.empty())
        Check(curl_multi_poll(multi_.get(), nullptr, 0, static_cast<int>(kPoll.count()), nullptr));
    }
    file_.close();
    if (!file_ || completed_ != artifact_.size)
      throw std::runtime_error("Incomplete update download");
    return true;
  }

 private:
  void Start(Part part, bool ranges) {
    auto request =
        MakeHttpsRequest(proxy_, request_url_, true, static_cast<long>(kTimeout.count()));
    auto* c = request.get();
    if (!c) throw std::runtime_error("Cannot initialize update request");
    auto& t = active_
                  .emplace(c, Transfer{std::move(request), active_mirror_, part, file_, cancel_, {}})
                  .first->second;
    auto set = [c](CURLoption option, auto value) {
      if (curl_easy_setopt(c, option, value) != CURLE_OK)
        throw std::runtime_error("Cannot configure update request");
    };
    if (ranges) {
      const auto range =
          std::to_string(part.offset) + "-" + std::to_string(part.offset + part.length - 1);
      t.expected_range = "bytes " + range + "/" + std::to_string(artifact_.size);
      set(CURLOPT_RANGE, range.c_str());
    }
#if defined(__linux__) && !defined(__OHOS__)
    for (const char* path :
         {"/etc/ssl/certs/ca-certificates.crt", "/etc/pki/tls/certs/ca-bundle.crt"}) {
      if (fs::exists(path)) {
        set(CURLOPT_CAINFO, path);
        break;
      }
    }
#endif
    if (has_fallback_) {
      set(CURLOPT_CONNECTTIMEOUT, kAutoFallbackConnectTimeoutSeconds);
    }
    set(CURLOPT_LOW_SPEED_LIMIT, 1L);
    set(CURLOPT_LOW_SPEED_TIME,
        has_fallback_ ? kAutoFallbackLowSpeedTimeSeconds : kDefaultLowSpeedTimeSeconds);
    set(CURLOPT_SUPPRESS_CONNECT_HEADERS, 1L);
    set(CURLOPT_HEADERFUNCTION, &Transfer::Header);
    set(CURLOPT_HEADERDATA, &t);
    set(CURLOPT_WRITEFUNCTION, &Transfer::Write);
    set(CURLOPT_WRITEDATA, &t);
    Check(curl_multi_add_handle(multi_.get(), c));
  }

  bool Finish(CURL* handle, CURLcode result, bool ranges) {
    auto& t = active_.at(handle);
    long status = 0;
    curl_easy_getinfo(handle, CURLINFO_RESPONSE_CODE, &status);
    if (cancel_) throw std::runtime_error("Update cancelled");
    if (t.disallowed_redirect) {
      throw std::runtime_error("Update download redirected to disallowed host");
    }
    if (ranges && (status == 200 || status == 416)) return false;
    // Built-in mirrors immediately downgrade from ranged transfer to a single-stream
    // GET on HTTP 429 or any range validation failure to avoid tripping rate limits.
    if (ranges && concurrency_.policy.downgrade_to_single_stream_on_429) {
      if (status == 429) {
        curl_off_t retry_after = 0;
        curl_easy_getinfo(handle, CURLINFO_RETRY_AFTER, &retry_after);
        throttled_on_range_ = true;
        if (retry_after > 0) range_retry_after_ = std::chrono::seconds(retry_after);
        return false;
      }
      if (t.invalid_content_range ||
          (result == CURLE_OK && status != 206 && AllowedEffectiveUrl(handle, active_mirror_))) {
        return false;
      }
    }
    const bool valid =
        result == CURLE_OK && AllowedEffectiveUrl(handle, active_mirror_) &&
        status == (ranges ? 206 : 200) && (!ranges || t.range_verified);
    if (valid && t.received == t.part.length) {
      completed_ += t.received;
    } else if (valid || Transient(result, status)) {
      // A short chunked response can end without a libcurl error.
      Retry(t, status, ranges);
    } else {
      if (status >= 400)
        throw std::runtime_error("Update download failed: HTTP " + std::to_string(status));
      throw std::runtime_error("Update download failed");
    }
    Check(curl_multi_remove_handle(multi_.get(), handle));
    active_.erase(handle);
    return true;
  }

  void Retry(Transfer& t, long status, bool ranges) {
    const auto now = Clock::now();
    curl_off_t retry_after = 0;
    curl_easy_getinfo(t.request.get(), CURLINFO_RETRY_AFTER, &retry_after);
    // Carry the longest outstanding server delay across whole-package retries.
    const auto delay = std::max(std::chrono::seconds(retry_after), 1s * (1 << t.part.retries));
    // In Auto mode with remaining fallback mirrors, fail fast on single-stream
    // 429/5xx/network errors so the caller immediately rotates to the next mirror.
    const unsigned max_retries = has_fallback_ ? (ranges ? 1u : 0u) : kMaxRetries;
    if (t.part.retries >= max_retries || delay >= kTimeout || now + delay >= deadline_) {
      const auto remaining = std::chrono::ceil<std::chrono::seconds>(resume_ - now);
      throw TransientDownloadError(
          status >= 400 ? "Update download failed: HTTP " + std::to_string(status)
                        : "Update download failed",
          std::max(remaining, delay));
    }
    // Several concurrent responses may report the same throttling event.
    // Drain requests already in flight and stop probing for this download.
    if (status == 429 && !throttled_) {
      concurrency_.limit = std::max<std::size_t>(1, concurrency_.limit / 2);
      throttled_ = true;
    }
    concurrency_.settled = true;
    resume_ = std::max(resume_, now + delay);
    ++t.part.retries;
    pending_.push_front(t.part);
  }

  const Artifact& artifact_;
  std::string request_url_;
  UpdateMirror active_mirror_;
  bool has_fallback_ = false;
  const HttpProxyRoute& proxy_;
  std::atomic<int>& progress_;
  const std::atomic<bool>& cancel_;
  Clock::time_point deadline_, resume_{};
  Concurrency concurrency_;
  bool throttled_ = false;
  bool throttled_on_range_ = false;
  std::chrono::seconds range_retry_after_{0};
  std::unique_ptr<CURLM, decltype(&curl_multi_cleanup)> multi_{curl_multi_init(),
                                                               curl_multi_cleanup};
  std::ofstream file_;
  std::deque<Part> pending_;
  std::map<CURL*, Transfer> active_;
  std::uint64_t completed_ = 0;
};
}  // namespace

bool IsAllowedDownloadUrl(std::string_view url) {
  return IsAllowedDownloadUrlForMirror(url, UpdateMirror::Direct);
}

void DownloadPackage(const Artifact& artifact, const fs::path& destination,
                     std::atomic<int>& progress, const std::atomic<bool>& cancel,
                     const HttpProxyRoute& proxy, UpdateMirror mirror,
                     std::optional<UpdateMirror> preferred_mirror) {
  if (!proxy.valid) throw std::runtime_error("Update proxy configuration unavailable");
  if (!artifact.size || artifact.size > kMaxPackageSize ||
      artifact.url != ExpectedDownloadUrl(artifact.version, artifact.filename))
    throw std::runtime_error("Invalid update request");
  if (!InitializeCurl()) throw std::runtime_error("Cannot initialize update download");

  const auto candidates = BuildMirrorAttemptOrder(mirror, preferred_mirror);
  const auto deadline = Clock::now() + kTimeout;
  std::optional<TransientDownloadError> last_transient;
  std::string last_error;

  for (std::size_t i = 0; i < candidates.size(); ++i) {
    if (cancel) throw std::runtime_error("Update cancelled");
    const auto active_mirror = candidates[i];
    const bool has_fallback = (i + 1 < candidates.size());
    const auto request_url = RewriteDownloadUrl(artifact.url, active_mirror);
    if (request_url.empty()) {
      last_error = "Invalid update request";
      continue;
    }
    try {
      bool use_single_stream = (artifact.size <= kMiB);
      if (!use_single_stream) {
        Download ranged(artifact, request_url, active_mirror, has_fallback, proxy, progress,
                        cancel, deadline);
        if (!ranged.Run(destination, true)) {
          use_single_stream = true;
          if (ranged.throttled_on_range()) {
            const auto pause = std::clamp(ranged.range_retry_after(), 1s, 3s);
            WaitCancelable(pause, cancel, deadline);
          }
        }
      }
      if (use_single_stream) {
        Download single(artifact, request_url, active_mirror, has_fallback, proxy, progress,
                        cancel, deadline);
        single.Run(destination, false);
      }
      if (cancel) throw std::runtime_error("Update cancelled");
      VerifyPackage(destination, artifact);
      progress = 100;
      return;
    } catch (const TransientDownloadError& error) {
      std::error_code ignored;
      fs::remove(destination, ignored);
      if (cancel) throw std::runtime_error("Update cancelled");
      last_transient = error;
      last_error = error.what();
      if (!has_fallback) throw;
    } catch (const std::exception& error) {
      std::error_code ignored;
      fs::remove(destination, ignored);
      if (cancel) throw std::runtime_error("Update cancelled");
      last_error = error.what();
      if (!has_fallback) {
        if (last_transient) throw *last_transient;
        throw;
      }
    }
  }

  if (last_transient) throw *last_transient;
  throw std::runtime_error(last_error.empty() ? "Update download failed" : last_error);
}

namespace {

struct OfficialManifestTransfer {
  CURL* handle = nullptr;
  UpdateMirror active_mirror = UpdateMirror::Direct;
  const std::atomic<bool>* cancel = nullptr;
  std::string body;
  bool disallowed_redirect = false;
  bool cancelled = false;

  static size_t Header(char* data, size_t size, size_t count, void* context) {
    auto& t = *static_cast<OfficialManifestTransfer*>(context);
    if (t.cancel && t.cancel->load()) {
      t.cancelled = true;
      return 0;
    }
    const size_t length = size * count;
    constexpr std::string_view location_name = "Location:";
    if (length >= location_name.size() &&
        curl_strnequal(data, location_name.data(), location_name.size())) {
      long status = 0;
      curl_easy_getinfo(t.handle, CURLINFO_RESPONSE_CODE, &status);
      if (status >= 300 && status < 400) {
        std::string_view value(data + location_name.size(), length - location_name.size());
        const auto start = value.find_first_not_of(" \t");
        const auto end = value.find_last_not_of(" \t\r\n");
        if (start == value.npos || end == value.npos ||
            !IsAllowedManifestRedirectForMirror(value.substr(start, end - start + 1),
                                                t.active_mirror)) {
          t.disallowed_redirect = true;
          return 0;
        }
      }
    }
    return length;
  }

  static size_t Write(char* data, size_t size, size_t count, void* context) {
    auto& t = *static_cast<OfficialManifestTransfer*>(context);
    if (t.cancel && t.cancel->load()) {
      t.cancelled = true;
      return 0;
    }
    constexpr size_t kMaxManifestBytes = 1024 * 1024;
    char* raw_url = nullptr;
    const bool allowed_url =
        t.handle &&
        curl_easy_getinfo(t.handle, CURLINFO_EFFECTIVE_URL, &raw_url) == CURLE_OK &&
        raw_url && IsAllowedManifestUrlForMirror(raw_url, t.active_mirror);
    if (size != 1 || count > kMaxManifestBytes - t.body.size() || !allowed_url ||
        t.disallowed_redirect) {
      return 0;
    }
    try {
      t.body.append(data, count);
      return count;
    } catch (...) {
      return 0;
    }
  }

  static int Progress(void* context, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    auto& t = *static_cast<OfficialManifestTransfer*>(context);
    if (t.cancel && t.cancel->load()) {
      t.cancelled = true;
      return 1;
    }
    return 0;
  }
};

}  // namespace

OfficialManifestCheck FetchOfficialSignedUpdate(
    const std::string& platform,
    const std::string& current_version,
    const HttpProxyRoute& proxy,
    UpdateMirror mirror,
    std::optional<UpdateMirror> preferred_mirror,
    const std::atomic<bool>* cancel) {
  OfficialManifestCheck outcome;
  if (cancel && cancel->load()) {
    outcome.error_code = "cancelled";
    outcome.error_message = "Update check cancelled";
    return outcome;
  }
  if (!proxy.valid) {
    outcome.error_code = "proxy_invalid";
    outcome.error_message = "Update proxy configuration unavailable";
    return outcome;
  }
  const std::string public_key = PublicKey();
  if (public_key.size() != 64) {
    outcome.error_code = "update_key_unavailable";
    outcome.error_message = "Official update verification key is unavailable";
    return outcome;
  }
  if (!InitializeCurl()) {
    outcome.error_code = "network_init_failed";
    outcome.error_message = "Cannot initialize HTTPS client";
    return outcome;
  }

  const auto configured_mirror = NormalizeUpdateMirror(mirror);
  const bool auto_mode = (configured_mirror == UpdateMirror::Auto);
  const auto candidates = BuildMirrorAttemptOrder(configured_mirror, preferred_mirror);

  bool saw_cert_error = false;
  std::string last_error_code = "network_error";
  std::string last_error_message = "Failed to fetch official update manifest";

  for (const auto candidate : candidates) {
    if (cancel && cancel->load()) {
      outcome.error_code = "cancelled";
      outcome.error_message = "Update check cancelled";
      return outcome;
    }
    const std::string url = RewriteManifestUrl(kOfficialManifestUrl, candidate);
    if (url.empty()) continue;

    const long timeout_s = auto_mode ? 6L : 12L;
    auto request = MakeHttpsRequest(proxy, url, true, timeout_s);
    auto* c = request.get();
    OfficialManifestTransfer transfer{c, candidate, cancel, {}, false, false};
    if (!c ||
        curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, (std::min)(timeout_s, 6L)) != CURLE_OK ||
        curl_easy_setopt(c, CURLOPT_SUPPRESS_CONNECT_HEADERS, 1L) != CURLE_OK ||
        curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, &OfficialManifestTransfer::Header) !=
            CURLE_OK ||
        curl_easy_setopt(c, CURLOPT_HEADERDATA, &transfer) != CURLE_OK ||
        curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, &OfficialManifestTransfer::Write) !=
            CURLE_OK ||
        curl_easy_setopt(c, CURLOPT_WRITEDATA, &transfer) != CURLE_OK ||
        curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L) != CURLE_OK ||
        curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, &OfficialManifestTransfer::Progress) !=
            CURLE_OK ||
        curl_easy_setopt(c, CURLOPT_XFERINFODATA, &transfer) != CURLE_OK) {
      last_error_code = "network_error";
      last_error_message = "Cannot configure update manifest request";
      continue;
    }
#if defined(__linux__) && !defined(__OHOS__)
    for (const char* path :
         {"/etc/ssl/certs/ca-certificates.crt", "/etc/pki/tls/certs/ca-bundle.crt",
          "/etc/ssl/cert.pem", "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem"}) {
      if (fs::exists(path)) {
        curl_easy_setopt(c, CURLOPT_CAINFO, path);
        break;
      }
    }
#endif

    const CURLcode code = curl_easy_perform(c);
    if (transfer.cancelled || (cancel && cancel->load())) {
      outcome.error_code = "cancelled";
      outcome.error_message = "Update check cancelled";
      return outcome;
    }

    long status = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
    char* raw_url = nullptr;
    const bool allowed_effective =
        curl_easy_getinfo(c, CURLINFO_EFFECTIVE_URL, &raw_url) == CURLE_OK && raw_url &&
        IsAllowedManifestUrlForMirror(raw_url, candidate);

    if (transfer.disallowed_redirect) {
      last_error_code = "disallowed_redirect";
      last_error_message = "Official manifest redirected to disallowed host";
      if (!auto_mode) break;
      continue;
    }

    if (code == CURLE_OK && status == 200 && allowed_effective) {
      auto verified = ParseOfficialManifestAndVerify(
          transfer.body, public_key, platform, current_version);
      if (verified.status == OfficialManifestCheck::Status::UpToDate ||
          verified.status == OfficialManifestCheck::Status::UpdateAvailable) {
        verified.effective_mirror = candidate;
        return verified;
      }
      last_error_code = verified.error_code;
      last_error_message = verified.error_message;
      // If direct official origin failed cryptographic/version validation, do not
      // silently mask it with a mirror unless running in Auto fallback over a mirror.
      if (!auto_mode || candidate == UpdateMirror::Direct) {
        if (verified.error_code == "signature_invalid" ||
            verified.error_code == "version_not_newer" ||
            verified.error_code == "untrusted_url") {
          return verified;
        }
      }
      continue;
    }

    if (code == CURLE_PEER_FAILED_VERIFICATION || code == CURLE_SSL_CACERT_BADFILE) {
      saw_cert_error = true;
      last_error_code = "certificate_error";
      last_error_message = "TLS certificate verification failed for update manifest";
      if (!auto_mode) break;
      continue;
    }

    last_error_code = "network_error";
    last_error_message = status >= 400
                             ? ("Update manifest HTTP " + std::to_string(status))
                             : std::string("Update manifest request failed: ") +
                                   curl_easy_strerror(code);
  }

  outcome.status = saw_cert_error ? OfficialManifestCheck::Status::CertificateError
                                  : OfficialManifestCheck::Status::Failed;
  outcome.error_code = last_error_code;
  outcome.error_message = last_error_message;
  return outcome;
}
}  // namespace crossdesk::updater
