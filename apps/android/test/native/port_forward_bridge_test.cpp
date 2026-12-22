/*
 * Copyright (c) 2026 by CrossDeck contributors, All Rights Reserved.
 */

#include <port_forward_bridge.h>

#include <asio/ip/tcp.hpp>
#include <asio/read.hpp>
#include <asio/write.hpp>
#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace crossdesk;
using namespace crossdesk::android_controller;
using namespace crossdesk::port_forward;
using nlohmann::json;

void Require(bool condition, const char* expr, int line) {
  if (!condition) {
    std::cerr << "FAIL at line " << line << ": " << expr << '\n';
    std::exit(1);
  }
}

#define CHECK(expr) Require((expr), #expr, __LINE__)

class LoopbackEchoServer {
 public:
  LoopbackEchoServer()
      : acceptor_(io_, asio::ip::tcp::endpoint(
                           asio::ip::make_address_v4("127.0.0.1"), 0)) {
    port_ = acceptor_.local_endpoint().port();
  }

  ~LoopbackEchoServer() { Stop(); }

  uint16_t Port() const { return port_; }

  void Start() {
    AcceptNext();
    thread_ = std::thread([this]() { io_.run(); });
  }

  void Stop() {
    if (stopped_.exchange(true)) return;
    asio::post(io_, [this]() {
      asio::error_code ec;
      acceptor_.close(ec);
      for (auto& sock : sockets_) {
        if (sock) sock->close(ec);
      }
      sockets_.clear();
    });
    if (thread_.joinable()) thread_.join();
  }

 private:
  void AcceptNext() {
    auto sock = std::make_shared<asio::ip::tcp::socket>(io_);
    acceptor_.async_accept(*sock, [this, sock](const asio::error_code& ec) {
      if (ec || stopped_.load()) return;
      sockets_.push_back(sock);
      PumpEcho(sock);
      AcceptNext();
    });
  }

  void PumpEcho(std::shared_ptr<asio::ip::tcp::socket> sock) {
    auto buf = std::make_shared<std::vector<char>>(8192);
    sock->async_read_some(
        asio::buffer(*buf),
        [this, sock, buf](const asio::error_code& ec, std::size_t n) {
          if (ec || n == 0 || stopped_.load()) return;
          asio::async_write(
              *sock, asio::buffer(buf->data(), n),
              [this, sock, buf](const asio::error_code& wec, std::size_t) {
                if (wec || stopped_.load()) return;
                PumpEcho(sock);
              });
        });
  }

  asio::io_context io_;
  asio::ip::tcp::acceptor acceptor_;
  uint16_t port_ = 0;
  std::atomic<bool> stopped_{false};
  std::vector<std::shared_ptr<asio::ip::tcp::socket>> sockets_;
  std::thread thread_;
};

void TestHostInfoTunnelAndPromoteRoundTrip() {
  const std::string tunnel_msg =
      BuildReadyHostInfoMessage("1.7.13", "", /*tunnel_only=*/true,
                                /*file_transfer_only=*/false);
  CHECK(!tunnel_msg.empty());

  RemoteAction parsed_tunnel{};
  CHECK(parsed_tunnel.from_json(tunnel_msg));
  CHECK(parsed_tunnel.type == ControlType::host_infomation);
  CHECK(parsed_tunnel.i.platform == HostPlatform::Android);
  CHECK(parsed_tunnel.i.file_transfer_only);
  CHECK(parsed_tunnel.i.tunnel_only);
  CHECK(parsed_tunnel.i.supports_video_codec_status);
  CHECK(parsed_tunnel.i.supports_cursor_image);
  FreeRemoteAction(parsed_tunnel);

  const std::string file_only_msg = BuildReadyHostInfoMessage(
      "1.7.13",
      R"([{"display_key":"main","width":1920,"height":1080}])",
      /*tunnel_only=*/false, /*file_transfer_only=*/true);
  CHECK(!file_only_msg.empty());
  const auto file_only_json = json::parse(file_only_msg);
  CHECK(file_only_json.contains("host_info"));
  CHECK(file_only_json["host_info"].value("file_transfer_only", false) == true);
  CHECK(file_only_json["host_info"].value("tunnel_only", false) == false);

  RemoteAction parsed_file_only{};
  CHECK(parsed_file_only.from_json(file_only_msg));
  CHECK(parsed_file_only.type == ControlType::host_infomation);
  CHECK(parsed_file_only.i.platform == HostPlatform::Android);
  CHECK(parsed_file_only.i.file_transfer_only);
  CHECK(!parsed_file_only.i.tunnel_only);
  CHECK(parsed_file_only.preferred_display_resolutions.empty());
  CHECK(parsed_file_only.i.supports_video_codec_status);
  CHECK(parsed_file_only.i.supports_cursor_image);
  FreeRemoteAction(parsed_file_only);

  const std::string desktop_msg = BuildReadyHostInfoMessage(
      "1.7.13", "", /*tunnel_only=*/false, /*file_transfer_only=*/false);
  RemoteAction parsed_desktop{};
  CHECK(parsed_desktop.from_json(desktop_msg));
  CHECK(!parsed_desktop.i.file_transfer_only);
  CHECK(!parsed_desktop.i.tunnel_only);
  FreeRemoteAction(parsed_desktop);

  const std::string promote_msg = BuildPromoteToDesktopMessage(
      "1.7.13", R"([{"display_key":"main","width":1920,"height":1080}])");
  const auto promote_json = json::parse(promote_msg);
  CHECK(promote_json.contains("host_info"));
  CHECK(promote_json["host_info"].contains("file_transfer_only"));
  CHECK(promote_json["host_info"]["file_transfer_only"] == false);
  CHECK(promote_json["host_info"].contains("tunnel_only"));
  CHECK(promote_json["host_info"]["tunnel_only"] == false);

  RemoteAction parsed_promote{};
  CHECK(parsed_promote.from_json(promote_msg));
  CHECK(parsed_promote.type == ControlType::host_infomation);
  CHECK(!parsed_promote.i.file_transfer_only);
  CHECK(!parsed_promote.i.tunnel_only);
  CHECK(parsed_promote.preferred_display_resolutions.size() == 1);
  FreeRemoteAction(parsed_promote);
}

void TestPolicyAndHostModeDisabled() {
  std::mutex tx_mutex;
  std::vector<std::vector<char>> sent_frames;
  auto bridge = std::make_shared<PortForwardBridge>(
      [&](const char* data, std::size_t size) -> int {
        std::lock_guard<std::mutex> lock(tx_mutex);
        sent_frames.emplace_back(data, data + size);
        return 0;
      });
  CHECK(bridge->Start());

  // Fail-closed before remote host_info arrives.
  auto res = json::parse(
      bridge->AddAndStartRule("r1", "SSH", 0, "127.0.0.1", 22, false));
  CHECK(res["ok"] == false);
  CHECK(res["error"] == "unsupported");

  // Supported but disabled on remote host.
  bridge->SetRemotePolicy(true, false, false);
  res = json::parse(
      bridge->AddAndStartRule("r1", "SSH", 0, "127.0.0.1", 22, false));
  CHECK(res["ok"] == false);
  CHECK(res["error"] == "policy_denied");

  // Loopback-only remote policy: must reject LAN even if caller passes allow_lan=true.
  bridge->SetRemotePolicy(true, true, false);
  res = json::parse(
      bridge->AddAndStartRule("r-lan", "LAN", 0, "192.168.1.10", 22, true));
  CHECK(res["ok"] == false);
  CHECK(res["error"] == "target_forbidden");

  // Invalid inputs rejected.
  res = json::parse(
      bridge->AddAndStartRule("", "SSH", 0, "127.0.0.1", 22, false));
  CHECK(res["ok"] == false);
  CHECK(res["error"] == "invalid_rule");
  res = json::parse(
      bridge->AddAndStartRule("bad id!", "SSH", 0, "127.0.0.1", 22, false));
  CHECK(res["ok"] == false);
  CHECK(res["error"] == "invalid_rule");
  res = json::parse(
      bridge->AddAndStartRule("r-zero", "SSH", 0, "127.0.0.1", 0, false));
  CHECK(res["ok"] == false);
  CHECK(res["error"] == "invalid_rule");

  // Metadata IP rejected even when remote allows LAN.
  bridge->SetRemotePolicy(true, true, true);
  res = json::parse(bridge->AddAndStartRule("r-meta", "Meta", 0,
                                            "169.254.169.254", 80, true));
  CHECK(res["ok"] == false);
  CHECK(res["error"] == "target_forbidden");

  // LAN rule succeeds when both remote and caller allow LAN.
  res = json::parse(
      bridge->AddAndStartRule("r-lan", "LAN", 0, "192.168.1.10", 22, true));
  CHECK(res["ok"] == true);
  CHECK(res["status"]["bind_host"] == "127.0.0.1");
  CHECK(res["status"]["state"] == static_cast<int>(RuleState::Listening));

  // Loopback rule also listening.
  auto res_lo = json::parse(
      bridge->AddAndStartRule("r-lo", "SSH", 0, "127.0.0.1", 22, false));
  CHECK(res_lo["ok"] == true);
  const uint16_t lo_port = res_lo["status"]["bound_local_port"].get<uint16_t>();
  CHECK(lo_port > 0);

  // Duplicate bound local port returns port_in_use.
  auto dup = json::parse(
      bridge->AddAndStartRule("r-dup", "Dup", lo_port, "127.0.0.1", 80, false));
  CHECK(dup["ok"] == false);
  CHECK(dup["error"] == "port_in_use");

  // Downgrading remote policy from LAN to LoopbackOnly stops LAN rule but keeps loopback rule.
  bridge->SetRemotePolicy(true, true, false);
  auto snap = json::parse(bridge->StatusesJson());
  CHECK(snap["lan_allowed"] == false);
  bool found_lan = false, found_lo = false;
  for (const auto& r : snap["rules"]) {
    if (r["id"] == "r-lan") {
      found_lan = true;
      CHECK(r["state"] == static_cast<int>(RuleState::Stopped));
    } else if (r["id"] == "r-lo") {
      found_lo = true;
      CHECK(r["state"] == static_cast<int>(RuleState::Listening));
    }
  }
  CHECK(found_lan && found_lo);

  // StartRule on r-lan is now rejected by policy.
  auto restart_lan = json::parse(bridge->StartRule("r-lan", true));
  CHECK(restart_lan["ok"] == false);
  CHECK(restart_lan["error"] == "target_forbidden");

  // Host mode is permanently Disabled: incoming remote OPEN must be denied with PolicyDenied.
  OpenRequest evil_open{};
  evil_open.addr_type = AddressType::Loopback;
  evil_open.host = "127.0.0.1";
  evil_open.port = lo_port;
  evil_open.initial_window = kDefaultStreamWindowBytes;
  const auto open_frame = EncodeOpen(99, evil_open);
  {
    std::lock_guard<std::mutex> lock(tx_mutex);
    sent_frames.clear();
  }
  bridge->OnReceiveFrame(open_frame.data(), open_frame.size());

  bool got_denied_ack = false;
  for (int i = 0; i < 100 && !got_denied_ack; ++i) {
    {
      std::lock_guard<std::mutex> lock(tx_mutex);
      for (const auto& frame : sent_frames) {
        FrameView view{};
        if (DecodeFrame(frame.data(), frame.size(), &view) &&
            view.header.type == FrameType::OpenAck &&
            view.header.stream_id == 99 &&
            (view.header.flags & kOpenAckFlagFailed) != 0 &&
            view.header.arg == static_cast<uint32_t>(ErrorCode::PolicyDenied)) {
          got_denied_ack = true;
          break;
        }
      }
    }
    if (!got_denied_ack) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  }
  CHECK(got_denied_ack);

  // Disabling remote policy stops all remaining rules.
  bridge->SetRemotePolicy(true, false, false);
  snap = json::parse(bridge->StatusesJson());
  for (const auto& r : snap["rules"]) {
    CHECK(r["state"] == static_cast<int>(RuleState::Stopped));
  }

  bridge->Stop();
}

void TestLoopbackForwardingAndBackpressure() {
  LoopbackEchoServer echo;
  echo.Start();

  std::shared_ptr<PortForwardBridge> client;
  std::shared_ptr<PortForwardEngine> host;
  std::atomic<int> would_block_budget{6};
  std::atomic<int> status_callbacks{0};
  std::mutex last_snap_mutex;
  std::string last_snap;

  EngineConfig host_cfg{};
  host_cfg.host_mode = PortForwardMode::LoopbackOnly;
  host_cfg.retry_interval_ms = 2;

  host = std::make_shared<PortForwardEngine>(
      [&](const char* data, std::size_t size) -> int {
        if (client) client->OnReceiveFrame(data, size);
        return 0;
      },
      host_cfg);

  EngineConfig client_cfg{};
  client_cfg.retry_interval_ms = 2;

  client = std::make_shared<PortForwardBridge>(
      [&](const char* data, std::size_t size) -> int {
        int remaining = would_block_budget.load(std::memory_order_relaxed);
        while (remaining > 0) {
          if (would_block_budget.compare_exchange_weak(remaining,
                                                       remaining - 1)) {
            return kSendWouldBlock;
          }
        }
        if (host) host->OnReceiveFrame(data, size);
        return 0;
      },
      [&](const std::string& snapshot) {
        ++status_callbacks;
        std::lock_guard<std::mutex> lock(last_snap_mutex);
        last_snap = snapshot;
      },
      client_cfg);

  CHECK(host->Start());
  CHECK(client->Start());
  client->SetRemotePolicy(true, true, false);

  const auto add_res = json::parse(client->AddAndStartRule(
      "ssh-echo", "SSH Echo", 0, "127.0.0.1", echo.Port(), false));
  CHECK(add_res["ok"] == true);
  const uint16_t local_port =
      add_res["status"]["bound_local_port"].get<uint16_t>();
  CHECK(local_port > 0);
  CHECK(status_callbacks.load() > 0);

  // Send 96 KiB (> 6 tunnel frames) through the forwarded TCP socket while
  // experiencing simulated -3 (kSendWouldBlock) backpressure.
  asio::io_context client_io;
  asio::ip::tcp::socket tcp_client(client_io);
  tcp_client.connect(asio::ip::tcp::endpoint(
      asio::ip::make_address_v4("127.0.0.1"), local_port));

  constexpr std::size_t kPayloadSize = 96 * 1024;
  std::vector<char> tx_data(kPayloadSize);
  for (std::size_t i = 0; i < kPayloadSize; ++i) {
    tx_data[i] = static_cast<char>((i * 31 + 7) & 0xFF);
  }
  std::vector<char> rx_data(kPayloadSize, 0);

  std::thread writer([&]() {
    asio::write(tcp_client, asio::buffer(tx_data));
  });
  asio::read(tcp_client, asio::buffer(rx_data));
  writer.join();
  CHECK(rx_data == tx_data);
  CHECK(would_block_budget.load() == 0);

  asio::error_code ec;
  tcp_client.close(ec);

  // Wait briefly for snapshot stats to reflect transferred bytes.
  bool stats_ok = false;
  for (int i = 0; i < 100 && !stats_ok; ++i) {
    const auto snap = json::parse(client->StatusesJson());
    for (const auto& r : snap["rules"]) {
      if (r["id"] == "ssh-echo" &&
          r["bytes_sent"].get<uint64_t>() >= kPayloadSize &&
          r["bytes_received"].get<uint64_t>() >= kPayloadSize &&
          r["total_connections"].get<uint64_t>() >= 1) {
        stats_ok = true;
      }
    }
    if (!stats_ok) std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  CHECK(stats_ok);

  // Stop -> Start -> Remove lifecycle.
  CHECK(client->StopRule("ssh-echo"));
  {
    asio::ip::tcp::socket probe(client_io);
    asio::error_code probe_ec;
    probe.connect(asio::ip::tcp::endpoint(
                      asio::ip::make_address_v4("127.0.0.1"), local_port),
                  probe_ec);
    CHECK(static_cast<bool>(probe_ec));
  }

  const auto start_res = json::parse(client->StartRule("ssh-echo", false));
  CHECK(start_res["ok"] == true);
  CHECK(start_res["status"]["state"] == static_cast<int>(RuleState::Listening));
  CHECK(client->RemoveRule("ssh-echo"));
  const auto after_remove = json::parse(client->StatusesJson());
  CHECK(after_remove["rules"].empty());

  client->Stop();
  host->Stop();
  echo.Stop();
}

void TestConcurrentTeardownNoUaf() {
  for (int iter = 0; iter < 10; ++iter) {
    auto peer_alive = std::make_shared<std::atomic<bool>>(true);
    std::mutex peer_mutex;
    std::atomic<bool> stopping{false};

    auto bridge = std::make_shared<PortForwardBridge>(
        [&](const char*, std::size_t) -> int {
          std::lock_guard<std::mutex> lock(peer_mutex);
          CHECK(peer_alive->load(std::memory_order_acquire));
          if (stopping.load(std::memory_order_acquire)) return -1;
          return kSendWouldBlock;
        },
        [&](const std::string& snapshot) {
          CHECK(peer_alive->load(std::memory_order_acquire));
          CHECK(!snapshot.empty());
        });

    CHECK(bridge->Start());
    bridge->SetRemotePolicy(true, true, false);
    const auto added = json::parse(
        bridge->AddAndStartRule("r-race", "Race", 0, "127.0.0.1", 22, false));
    CHECK(added["ok"] == true);
    const uint16_t port = added["status"]["bound_local_port"].get<uint16_t>();

    // Open a local TCP connection and concurrently push frames while tearing down.
    std::atomic<bool> stop_feed{false};
    std::thread feeder([&]() {
      const auto ping = EncodePing(42);
      while (!stop_feed.load(std::memory_order_acquire)) {
        bridge->OnReceiveFrame(ping.data(), ping.size());
        (void)bridge->StatusesJson();
      }
    });

    asio::io_context io;
    asio::ip::tcp::socket sock(io);
    asio::error_code ec;
    sock.connect(
        asio::ip::tcp::endpoint(asio::ip::make_address_v4("127.0.0.1"), port),
        ec);
    if (!ec) {
      const std::string payload = "SSH-2.0-Test\r\n";
      asio::write(sock, asio::buffer(payload), ec);
    }

    // Mirror ~Session(): stopping=true -> Stop() engine -> mark peer destroyed.
    stopping.store(true, std::memory_order_release);
    bridge->Stop();
    {
      std::lock_guard<std::mutex> lock(peer_mutex);
      peer_alive->store(false, std::memory_order_release);
    }

    stop_feed.store(true, std::memory_order_release);
    feeder.join();
    sock.close(ec);
  }
}

}  // namespace

int main() {
  TestHostInfoTunnelAndPromoteRoundTrip();
  std::cout << "PASS: HostInfo tunnel_only & promote_to_desktop round-trip\n";
  TestPolicyAndHostModeDisabled();
  std::cout << "PASS: remote policy filtering, validation & host_mode=Disabled\n";
  TestLoopbackForwardingAndBackpressure();
  std::cout << "PASS: real TCP loopback forwarding, -3 backpressure & rule lifecycle\n";
  TestConcurrentTeardownNoUaf();
  std::cout << "PASS: concurrent teardown lifecycle safety (no UAF)\n";
  return 0;
}
