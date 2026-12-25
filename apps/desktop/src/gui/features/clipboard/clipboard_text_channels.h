/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-04
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _CLIPBOARD_TEXT_CHANNELS_H_
#define _CLIPBOARD_TEXT_CHANNELS_H_

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>

#include "clipboard_write_receipt.h"
#include "stream_names.h"
#include "web_clipboard_protocol.h"

namespace crossdesk {

// Both formats share the ordered native clipboard stream. A text frame has
// an embedded NUL in its kind field, which cannot occur in legacy UTF-8 text.
// Peers advertising write acknowledgments use framed text even for short copies.
// Optional rich HTML frames use kind=kHtml (11), which older peers ignore safely.
class ClipboardTextChannels {
 public:
  static constexpr size_t kMaxTextBytes = 4 * 1024 * 1024;
  static constexpr size_t kMaxHtmlBytes = 4 * 1024 * 1024;
  static constexpr uint32_t kHtml = 11;
  static constexpr char kRichHtmlMagic[4] = {'C', 'D', 'H', 'T'};
  static constexpr size_t kRichHtmlHeaderBytes = 12;
  static constexpr auto kWriteTimeout = std::chrono::milliseconds(750);

  struct RichTextPayload {
    std::string html;
    std::string plain;
  };

  static uint64_t RichContentDigest(std::string_view html,
                                    std::string_view plain) noexcept {
    uint64_t h = 14695981039346656037ULL;
    auto feed = [&](std::string_view s) {
      for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ULL;
      }
      h ^= 0xffu;
      h *= 1099511628211ULL;
    };
    feed(html);
    feed(plain);
    return h ? h : 1ULL;
  }

  static std::string EncodeRichHtmlPayload(std::string_view html,
                                           std::string_view plain) {
    if (html.empty() || html.size() > kMaxHtmlBytes ||
        plain.size() > kMaxTextBytes ||
        html.size() > kMaxHtmlBytes - kRichHtmlHeaderBytes ||
        plain.size() > kMaxHtmlBytes - kRichHtmlHeaderBytes - html.size()) {
      return {};
    }
    if (!web_clipboard::ValidText(html, kMaxHtmlBytes)) return {};
    if (!plain.empty() && !web_clipboard::ValidText(plain, kMaxTextBytes)) return {};
    std::string out(kRichHtmlHeaderBytes, '\0');
    std::memcpy(out.data(), kRichHtmlMagic, 4);
    web_clipboard::Write32(out.data() + 4, static_cast<uint32_t>(html.size()));
    web_clipboard::Write32(out.data() + 8, static_cast<uint32_t>(plain.size()));
    out.append(html);
    out.append(plain);
    return out;
  }

  static bool DecodeRichHtmlPayload(std::string_view data, RichTextPayload& out) {
    if (data.size() < kRichHtmlHeaderBytes || data.size() > kMaxHtmlBytes) return false;
    if (std::memcmp(data.data(), kRichHtmlMagic, 4) != 0) return false;
    const uint32_t html_len = web_clipboard::Read32(data.data() + 4);
    const uint32_t plain_len = web_clipboard::Read32(data.data() + 8);
    const size_t body = data.size() - kRichHtmlHeaderBytes;
    if (html_len == 0 || html_len > body || plain_len != body - html_len) {
      return false;
    }
    const std::string_view html = data.substr(kRichHtmlHeaderBytes, html_len);
    const std::string_view plain = data.substr(kRichHtmlHeaderBytes + html_len, plain_len);
    if (!web_clipboard::ValidText(html, kMaxHtmlBytes)) return false;
    if (!plain.empty() && !web_clipboard::ValidText(plain, kMaxTextBytes)) return false;
    out.html.assign(html);
    out.plain.assign(plain);
    return true;
  }

  // Standard Windows CF_HTML ("HTML Format") envelope helpers.
  static std::string BuildWindowsCfHtml(std::string_view html_fragment) {
    if (html_fragment.empty()) return {};
    static constexpr std::string_view kPrefix =
        "<html><body><!--StartFragment-->";
    static constexpr std::string_view kSuffix =
        "<!--EndFragment--></body></html>";
    // Fixed-width 10-digit offsets per Microsoft CF_HTML spec (Version:0.9).
    constexpr size_t kHeaderLen = 105;
    const size_t start_html = kHeaderLen;
    const size_t start_frag = start_html + kPrefix.size();
    const size_t end_frag = start_frag + html_fragment.size();
    const size_t end_html = end_frag + kSuffix.size();
    char header[128];
    const int n = std::snprintf(
        header, sizeof(header),
        "Version:0.9\r\n"
        "StartHTML:%010zu\r\n"
        "EndHTML:%010zu\r\n"
        "StartFragment:%010zu\r\n"
        "EndFragment:%010zu\r\n",
        start_html, end_html, start_frag, end_frag);
    if (n <= 0) return {};
    std::string result;
    result.reserve(static_cast<size_t>(n) + kPrefix.size() +
                   html_fragment.size() + kSuffix.size());
    result.append(header, static_cast<size_t>(n));
    result.append(kPrefix);
    result.append(html_fragment);
    result.append(kSuffix);
    return result;
  }

  static std::string ExtractHtmlFromWindowsCfHtml(std::string_view cf_html) {
    if (cf_html.empty()) return {};
    constexpr size_t kHeaderScanLimit = 1024;
    const std::string_view header_view =
        cf_html.substr(0, (std::min)(cf_html.size(), kHeaderScanLimit));
    auto find_header_key = [&](std::string_view key) -> size_t {
      size_t from = 0;
      while (from < header_view.size()) {
        const size_t pos = header_view.find(key, from);
        if (pos == std::string_view::npos) return std::string_view::npos;
        if (pos == 0 || header_view[pos - 1] == '\n' || header_view[pos - 1] == '\r') {
          return pos;
        }
        from = pos + 1;
      }
      return std::string_view::npos;
    };
    const bool has_cf_header =
        find_header_key("StartFragment:") != std::string_view::npos ||
        find_header_key("StartHTML:") != std::string_view::npos;
    auto parse_offset = [&](std::string_view key, size_t& val) -> bool {
      const size_t pos = find_header_key(key);
      if (pos == std::string_view::npos) return false;
      size_t p = pos + key.size();
      while (p < cf_html.size() && (cf_html[p] == ' ' || cf_html[p] == '\t')) ++p;
      if (p >= cf_html.size() || cf_html[p] < '0' || cf_html[p] > '9') return false;
      const size_t max_val = cf_html.size();
      size_t parsed = 0;
      while (p < cf_html.size() && cf_html[p] >= '0' && cf_html[p] <= '9') {
        const size_t digit = static_cast<size_t>(cf_html[p++] - '0');
        if (digit > max_val || parsed > (max_val - digit) / 10u) return false;
        parsed = parsed * 10u + digit;
      }
      if (p < cf_html.size() && cf_html[p] != '\r' && cf_html[p] != '\n' &&
          cf_html[p] != ' ' && cf_html[p] != '\t') {
        return false;
      }
      val = parsed;
      return true;
    };
    auto extract_validated = [&](size_t start, size_t end) -> std::string {
      if (start >= end || end > cf_html.size()) return {};
      const size_t len = end - start;
      if (len > kMaxHtmlBytes) return {};
      const std::string_view slice = cf_html.substr(start, len);
      if (!web_clipboard::ValidText(slice, kMaxHtmlBytes)) return {};
      return std::string(slice);
    };
    size_t start_frag = 0, end_frag = 0;
    if (parse_offset("StartFragment:", start_frag) &&
        parse_offset("EndFragment:", end_frag)) {
      if (auto extracted = extract_validated(start_frag, end_frag); !extracted.empty()) {
        return extracted;
      }
    }
    size_t start_html = 0, end_html = 0;
    if (parse_offset("StartHTML:", start_html) &&
        parse_offset("EndHTML:", end_html)) {
      if (auto extracted = extract_validated(start_html, end_html); !extracted.empty()) {
        return extracted;
      }
    }
    if (has_cf_header) return {};
    // Raw HTML fragment without CF_HTML headers.
    if (web_clipboard::ValidText(cf_html, kMaxHtmlBytes)) {
      return std::string(cf_html);
    }
    return {};
  }

  using WriteState = ClipboardWriteReceipt::State;
  using Receipt = ClipboardWriteReceipt;

  void SetSupport(const std::string& remote, bool supported, bool acknowledges = false,
                  bool manual = false, bool html_supported = true) {
    std::lock_guard lock(mutex_);
    auto& peer = *PeerFor(remote);
    peer.supports_chunks = supported;
    peer.acknowledges = acknowledges;
    peer.manual = manual;
    peer.supports_html = (supported || acknowledges) && html_supported;
    if (manual) peer.protected_revision = 0;
    if (!acknowledges && peer.receipt) {
      peer.receipt->state = WriteState::Rejected;
      peer.receipt.reset();
    }
  }

  void SetHtmlSupport(const std::string& remote, bool supported) {
    std::lock_guard lock(mutex_);
    PeerFor(remote)->supports_html = supported;
  }

  bool SupportsHtml(const std::string& remote) {
    std::lock_guard lock(mutex_);
    const auto it = peers_.find(remote);
    return it != peers_.end() && it->second->supports_html;
  }

  void Forget(const std::string& remote) {
    std::lock_guard lock(mutex_);
    peers_.erase(remote);
  }

  std::shared_ptr<Receipt> LastWrite(const std::string& remote, uint64_t revision) {
    std::lock_guard lock(mutex_);
    const auto it = peers_.find(remote);
    if (it == peers_.end()) return {};
    const auto& receipt = it->second->receipt;
    return receipt && receipt->revision == revision ? receipt : nullptr;
  }

  void SupersedeWrite(const std::string& remote) {
    std::lock_guard lock(mutex_);
    const auto it = peers_.find(remote);
    if (it == peers_.end() || !it->second->receipt) return;
    it->second->receipt->state = WriteState::Rejected;
    it->second->receipt.reset();
  }

  std::shared_ptr<Receipt> StartWrite(const std::string& remote, uint64_t revision) {
    std::lock_guard lock(mutex_);
    const auto it = peers_.find(remote);
    if (it == peers_.end() || !it->second->acknowledges) return {};
    auto& receipt = it->second->receipt;
    if (receipt) receipt->state = WriteState::Rejected;
    if (!++next_request_) ++next_request_;
    receipt = std::make_shared<Receipt>(next_request_, revision);
    return receipt;
  }

  void Acknowledge(const std::string& remote, uint32_t id, bool applied) {
    std::lock_guard lock(mutex_);
    const auto it = peers_.find(remote);
    if (it == peers_.end()) return;
    const auto& receipt = it->second->receipt;
    if (receipt && receipt->id == id)
      receipt->state = applied ? WriteState::Applied : WriteState::Rejected;
  }

  // If even the notification cannot get through, the viewer can still have
  // one old copy waiting for focus. Protect this revision from that write.
  uint32_t ProtectLocalCopy(const std::string& remote, uint64_t revision) {
    std::lock_guard lock(mutex_);
    auto& peer = *PeerFor(remote);
    if (peer.manual) return 0;
    peer.protected_revision = revision;
    // Raw-text clients must never receive a binary control packet.
    peer.notice = 0;
    if (peer.supports_chunks || peer.acknowledges) {
      if (!++next_request_) ++next_request_;
      peer.notice = next_request_;
    }
    return peer.notice;
  }

  void ConfirmLocalCopy(const std::string& remote, uint32_t id) {
    std::lock_guard lock(mutex_);
    const auto it = peers_.find(remote);
    if (id && it != peers_.end() && it->second->notice == id)
      it->second->protected_revision = 0;
  }

  enum class SendResult { Sent, PeerLimit, TooLarge, Failed };

  template <typename SendPacket>
  SendResult Send(const std::string& remote, std::string_view text, SendPacket send,
                  uint32_t request = 0) {
    if (text.size() > kMaxTextBytes) return SendResult::TooLarge;
    if (!request && text.size() <= kMaxClipboardBytes)
      return send(text) ? SendResult::Sent : SendResult::Failed;

    std::weak_ptr<Peer> connection;
    {
      std::lock_guard lock(mutex_);
      const auto it = peers_.find(remote);
      if (it == peers_.end() || !(request ? it->second->acknowledges : it->second->supports_chunks)) return SendResult::PeerLimit;
      connection = it->second;
    }
    const bool sent = web_clipboard::SendText(text, request, web_clipboard::kChunkBytes,
        [&](const std::string& frame) { return !connection.expired() && send(frame); },
        kMaxTextBytes);
    return sent ? SendResult::Sent : SendResult::Failed;
  }

  template <typename SendPacket>
  SendResult SendHtml(const std::string& remote, std::string_view html,
                      std::string_view plain, SendPacket send,
                      uint32_t request = 0) {
    if (html.empty()) return SendResult::Failed;
    const std::string encoded = EncodeRichHtmlPayload(html, plain);
    if (encoded.empty()) return SendResult::TooLarge;

    std::weak_ptr<Peer> connection;
    {
      std::lock_guard lock(mutex_);
      const auto it = peers_.find(remote);
      if (it == peers_.end() || !it->second->supports_html) {
        return SendResult::PeerLimit;
      }
      connection = it->second;
    }
    const size_t chunk = web_clipboard::kChunkBytes - web_clipboard::kHeaderBytes;
    for (size_t offset = 0; offset < encoded.size(); offset += chunk) {
      const auto frame = web_clipboard::Frame(
          kHtml, request, static_cast<uint32_t>(encoded.size()),
          static_cast<uint32_t>(offset),
          std::string_view(encoded).substr(offset, chunk));
      if (connection.expired() || !send(frame)) return SendResult::Failed;
    }
    return SendResult::Sent;
  }

  // The local clipboard at the start of a remote copy, before reassembly
  // or the UI queue can give a newer local copy time to arrive.
  struct LocalVersion {
    uint64_t change = 0;
    uint64_t revision = 0;
  };

  // Keep only the identity of the last successful write. A query may race
  // the UI write, so an unknown request must not produce a rejection.
  void RecordApplied(const std::string& remote, uint32_t id, LocalVersion local) {
    std::lock_guard lock(mutex_);
    const auto it = peers_.find(remote);
    if (it == peers_.end()) return;
    it->second->applied_id = id;
    it->second->applied_local = local;
  }

  void RecordAppliedHtmlDigest(const std::string& remote, uint64_t digest) {
    std::lock_guard lock(mutex_);
    const auto it = peers_.find(remote);
    if (it == peers_.end()) return;
    it->second->applied_html_digest = digest;
  }

  bool MatchesAppliedHtmlDigest(const std::string& remote, uint64_t digest) {
    if (!digest) return false;
    std::lock_guard lock(mutex_);
    const auto it = peers_.find(remote);
    return it != peers_.end() && it->second->applied_html_digest == digest;
  }

  bool StillApplied(const std::string& remote, uint32_t id, LocalVersion current) {
    std::lock_guard lock(mutex_);
    const auto it = peers_.find(remote);
    if (it == peers_.end() || !id || it->second->applied_id != id) return false;
    const auto& local = it->second->applied_local;
    return local.revision == current.revision && local.change == current.change;
  }

  struct Value {
    std::string text = {};
    std::weak_ptr<void> connection = {};
    uint32_t request = 0;
    LocalVersion local = {};
    bool superseded = false;
    std::string html = {};
    bool is_html = false;
    uint64_t rich_digest = 0;
  };

  // An unfocused viewer needs the copy boundary, but must not buffer the text.
  // A later fragment can arrive after another local copy.
  static bool StartsText(std::string_view packet) {
    namespace clip = web_clipboard;
    if (packet.size() > kMaxClipboardBytes) return false;
    if (packet.size() >= clip::kHeaderBytes && clip::Read32(packet.data()) == kHtml) {
      const auto total = clip::Read32(packet.data() + 8);
      const auto offset = clip::Read32(packet.data() + 12);
      const auto bytes = packet.substr(clip::kHeaderBytes);
      return offset == 0 && total >= kRichHtmlHeaderBytes && total <= kMaxHtmlBytes &&
             !bytes.empty() && bytes.size() <= total && bytes.size() <= clip::kChunkBytes;
    }
    if (packet.size() < clip::kHeaderBytes || clip::Read32(packet.data()) != clip::kText)
      return clip::ValidText(packet, kMaxClipboardBytes);
    const auto total = clip::Read32(packet.data() + 8);
    const auto offset = clip::Read32(packet.data() + 12);
    const auto bytes = packet.substr(clip::kHeaderBytes);
    if (offset || total > kMaxTextBytes || bytes.empty() ||
        bytes.size() > total || bytes.size() > clip::kChunkBytes) return false;
    // Only complete frames are guaranteed to end on a UTF-8 boundary.
    return bytes.size() == total ? clip::ValidText(bytes) : bytes.find('\0') == bytes.npos;
  }

  // Called only after admission. HostInfo and clipboard use different
  // streams, so the first chunk can arrive before the sender's HostInfo.
  Value Receive(const std::string& remote, std::string_view data,
                uint64_t generation, uint64_t input_generation, LocalVersion local) {
    std::lock_guard lock(mutex_);
    if (data.empty() || data.size() > kMaxClipboardBytes) {
      const auto it = peers_.find(remote);
      if (it != peers_.end()) {
        it->second->assembler.Cancel();
        it->second->html_assembler.Cancel();
      }
      return {};
    }
    const auto& peer = PeerFor(remote);
    if (peer->generation != generation || peer->input_generation != input_generation) {
      peer->assembler.Cancel();
      peer->html_assembler.Cancel();
      peer->generation = generation;
      peer->input_generation = input_generation;
    }
    Value value;
    if (data.size() >= web_clipboard::kHeaderBytes &&
        web_clipboard::Read32(data.data()) == kHtml) {
      peer->supports_html = true;
      if (!web_clipboard::Read32(data.data() + 12)) peer->html_local = local;
      auto assembled = peer->html_assembler.Receive(data, kMaxHtmlBytes);
      RichTextPayload rich;
      if (!assembled.empty() && DecodeRichHtmlPayload(assembled, rich)) {
        value.text = std::move(rich.plain);
        value.html = std::move(rich.html);
        value.is_html = true;
        value.rich_digest = RichContentDigest(value.html, value.text);
        value.connection = peer;
        value.request = web_clipboard::Read32(data.data() + 4);
        value.local = peer->html_local;
      }
    } else if (data.size() >= web_clipboard::kHeaderBytes &&
               web_clipboard::Read32(data.data()) == web_clipboard::kText) {
      peer->html_assembler.Cancel();
      if (!web_clipboard::Read32(data.data() + 12)) peer->local = local;
      value = {peer->assembler.ReceiveText(data, kMaxTextBytes), peer,
               web_clipboard::Read32(data.data() + 4), peer->local};
    } else {
      peer->assembler.Cancel();
      peer->html_assembler.Cancel();
      if (data.find('\0') != std::string_view::npos) return {};
      value = {std::string(data), peer, 0, local};
    }
    // The acknowledgment and writes share an ordered stream. Decide here,
    // before a later acknowledgment can release a write queued for the UI.
    if ((!value.text.empty() || !value.html.empty()) && peer->protected_revision &&
        peer->protected_revision == value.local.revision) {
      value.superseded = true;
      peer->protected_revision = 0;
    }
    return value;
  }

 private:
  class HtmlAssembler {
   public:
    uint32_t Cancel() {
      const auto req = id_;
      Reset();
      return req;
    }

    std::string Receive(std::string_view frame, size_t limit) {
      namespace clip = web_clipboard;
      if (frame.size() < clip::kHeaderBytes ||
          frame.size() > clip::kHeaderBytes + clip::kChunkBytes) {
        return Reset();
      }
      const auto kind = clip::Read32(frame.data());
      const auto id = clip::Read32(frame.data() + 4);
      const auto total = clip::Read32(frame.data() + 8);
      const auto offset = clip::Read32(frame.data() + 12);
      const auto bytes = frame.substr(clip::kHeaderBytes);
      if (kind != kHtml || total < kRichHtmlHeaderBytes || total > limit ||
          bytes.empty() || offset > total || bytes.size() > total - offset) {
        return Reset();
      }
      if (offset == 0) {
        buf_.clear();
        id_ = id;
        total_ = total;
      }
      if (id != id_ || total != total_ || offset != buf_.size()) return Reset();
      buf_.append(bytes);
      if (buf_.size() != total_) return {};
      auto result = std::move(buf_);
      Reset();
      return result;
    }

   private:
    std::string Reset() {
      std::string{}.swap(buf_);
      id_ = 0;
      total_ = 0;
      return {};
    }
    std::string buf_;
    uint32_t id_ = 0;
    uint32_t total_ = 0;
  };

  struct Peer {
    ~Peer() { if (receipt) receipt->state = WriteState::Rejected; }
    bool supports_chunks = false;
    bool acknowledges = false;
    bool manual = false;
    bool supports_html = false;
    std::shared_ptr<Receipt> receipt;
    uint64_t generation = 0, input_generation = 0;
    uint64_t protected_revision = 0;
    uint32_t notice = 0;
    uint32_t applied_id = 0;
    uint64_t applied_html_digest = 0;
    LocalVersion applied_local;
    LocalVersion local;
    LocalVersion html_local;
    web_clipboard::Assembler assembler;
    HtmlAssembler html_assembler;
  };
  const std::shared_ptr<Peer>& PeerFor(const std::string& remote) {
    auto& peer = peers_[remote];
    if (!peer) peer = std::make_shared<Peer>();
    return peer;
  }
  uint32_t next_request_ = 0;
  std::mutex mutex_;
  std::unordered_map<std::string, std::shared_ptr<Peer>> peers_;
};

}  // namespace crossdesk

#endif
