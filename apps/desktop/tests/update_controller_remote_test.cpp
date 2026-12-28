#include "updater/update_controller.h"
#include "updater/update_platform.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

std::mutex g_download_gate_mutex;
std::promise<void>* g_download_started = nullptr;
std::shared_future<void> g_release_download;
std::atomic<int> g_download_calls{0};
std::filesystem::path g_test_root;

void ResetDownloadGate(std::promise<void>* started,
                       std::shared_future<void> release) {
  std::lock_guard<std::mutex> lock(g_download_gate_mutex);
  g_download_started = started;
  g_release_download = std::move(release);
}

bool Expect(bool cond, const char* msg) {
  if (cond) return true;
  std::cerr << "[FAIL] " << msg << '\n';
  return false;
}

}  // namespace

namespace crossdesk::updater {

std::string PublicKey() { return std::string(64, 'a'); }
std::string BuildVersion() { return "1.8.5-4"; }
std::string CurrentUpdateVersion() { return "1.8.5-4"; }

std::string PlatformKey(const fs::path&, bool) { return "linux-amd64"; }

Artifact VerifyEnvelope(const std::string& envelope, const std::string&,
                        const std::string& platform, const std::string&) {
  if (envelope.empty()) throw std::runtime_error("empty envelope");
  Artifact art{};
  art.platform = platform;
  art.version = "1.8.5-5";
  art.filename = "crossdeck.deb";
  art.url = "https://github.com/Dawnnnnnn/crossdeck/releases/download/v1.8.5-5/crossdeck.deb";
  art.sha256 = std::string(64, 'b');
  art.size = 16;
  return art;
}

void VerifyPackage(const fs::path& file, const Artifact&) {
  std::error_code ec;
  if (!fs::is_regular_file(file, ec)) {
    throw std::runtime_error("package missing");
  }
}

void CopyPackage(const fs::path& source, const fs::path& destination,
                 const Artifact&) {
  fs::copy_file(source, destination, fs::copy_options::overwrite_existing);
}

void DownloadPackage(const Artifact&, const fs::path& destination,
                     std::atomic<int>& progress,
                     const std::atomic<bool>& cancel,
                     const HttpProxyRoute&, UpdateMirror,
                     std::optional<UpdateMirror>) {
  ++g_download_calls;
  progress = 25;
  std::shared_future<void> wait_release;
  {
    std::lock_guard<std::mutex> lock(g_download_gate_mutex);
    if (g_download_started) {
      g_download_started->set_value();
      g_download_started = nullptr;
    }
    wait_release = g_release_download;
  }
  if (wait_release.valid()) {
    wait_release.wait();
  }
  if (cancel.load()) {
    throw std::runtime_error("Update cancelled");
  }
  std::ofstream out(destination, std::ios::binary | std::ios::trunc);
  out << "mock-package-data";
  progress = 100;
}

std::string ReadText(const fs::path& file, std::size_t) {
  std::ifstream in(file, std::ios::binary);
  if (!in) throw std::runtime_error("read failed");
  return std::string(std::istreambuf_iterator<char>(in), {});
}

void WriteText(const fs::path& file, const std::string& text) {
  fs::create_directories(file.parent_path());
  std::ofstream out(file, std::ios::binary | std::ios::trunc);
  out << text;
}

fs::path PrivateDirectory() {
  static std::atomic<int> counter{0};
  const fs::path dir = g_test_root / ("job-" + std::to_string(++counter));
  fs::create_directories(dir);
  return dir;
}

std::string PathUtf8(const fs::path& path) { return path.string(); }

RemoteUpdateCapability QueryRemoteUpdateCapabilityForBuild(bool) {
  return {true, false, true, ""};
}

OfficialManifestCheck FetchOfficialSignedUpdate(
    const std::string&, const std::string&, const HttpProxyRoute&,
    UpdateMirror, std::optional<UpdateMirror>, const std::atomic<bool>*) {
  OfficialManifestCheck res{};
  res.status = OfficialManifestCheck::Status::UpToDate;
  res.latest_version = "1.8.5-4";
  return res;
}

fs::path ExecutablePath() { return g_test_root / "crossdeck"; }

fs::path HelperPath(const fs::path&) {
  const fs::path helper = g_test_root / "crossdeck_updater";
  if (!fs::exists(helper)) {
    WriteText(helper, "mock-helper");
  }
  return helper;
}

bool SupportedInstallation(const fs::path&) { return true; }
void Launch(const fs::path&, const std::vector<std::string>&) {}
std::vector<std::string> RestartArguments() { return {}; }
bool MaintenanceActive(const fs::path&) { return false; }

}  // namespace crossdesk::updater

int main() {
  using crossdesk::updater::Artifact;
  using crossdesk::updater::Controller;
  using crossdesk::updater::OfficialManifestCheck;
  using crossdesk::updater::RemoteUpdateCapability;
  using crossdesk::updater::RemoteUpdateRequest;
  using crossdesk::updater::RemoteUpdateState;

  bool ok = true;

  // 1. Exhaustive unit assertions on Controller::AllowsRemoteUpdateTrigger.
  ok &= Expect(
      Controller::AllowsRemoteUpdateTrigger(
          /*check_only=*/true, /*remote_active=*/false,
          /*has_remote_check=*/false, /*has_remote_prefetch=*/false,
          /*has_service_trigger=*/false, /*service_active=*/false,
          /*local_busy=*/true, /*local_downloading_in_background=*/true,
          /*local_ready=*/false),
      "check_only must be allowed while local background download is running");
  ok &= Expect(
      !Controller::AllowsRemoteUpdateTrigger(
          /*check_only=*/false, false, false, false, false, false,
          /*local_busy=*/true, /*local_downloading_in_background=*/true,
          /*local_ready=*/false),
      "start_upgrade must be rejected while local background download is running");
  ok &= Expect(
      !Controller::AllowsRemoteUpdateTrigger(
          /*check_only=*/true, false, false, false, false, false,
          /*local_busy=*/true, /*local_downloading_in_background=*/false,
          /*local_ready=*/false),
      "check_only must be rejected during manual/idle local install");
  ok &= Expect(
      !Controller::AllowsRemoteUpdateTrigger(
          /*check_only=*/true, false, false, false, false, false,
          /*local_busy=*/false, false, /*local_ready=*/true),
      "check_only must be rejected when local update is Ready to commit");
  ok &= Expect(
      !Controller::AllowsRemoteUpdateTrigger(
          /*check_only=*/true, /*remote_active=*/true, false, false, false,
          false, false, false, false),
      "re-entrant remote check must be rejected while remote update is active");
  ok &= Expect(
      !Controller::AllowsRemoteUpdateTrigger(
          /*check_only=*/true, false, /*has_remote_check=*/true, false, false,
          false, false, false, false),
      "re-entrant remote check must be rejected while check future is valid");

  // 2. Real Controller async lifecycle: check_only succeeds cleanly while a
  //    background prefetch is actively downloading, whereas start_upgrade is
  //    blocked until the background download completes.
  const auto pid_tag =
      std::to_string(static_cast<unsigned long long>(
          std::chrono::steady_clock::now().time_since_epoch().count()));
  g_test_root = std::filesystem::temp_directory_path() /
                ("crossdeck-upd-ctrl-test-" + pid_tag);
  std::error_code ec;
  std::filesystem::create_directories(g_test_root, ec);

  {
    std::promise<void> bg_started;
    auto bg_started_fut = bg_started.get_future();
    std::promise<void> bg_release;
    auto bg_release_fut = bg_release.get_future().share();
    ResetDownloadGate(&bg_started, bg_release_fut);

    std::atomic<int> manifest_calls{0};
    Controller::RemoteOps ops{};
    ops.query_capability = []() {
      return RemoteUpdateCapability{true, false, true, ""};
    };
    ops.current_version = []() { return std::string("1.8.5-4"); };
    ops.platform_key = []() { return std::string("linux-amd64"); };
    ops.maintenance_active = []() { return false; };
    ops.fetch_manifest = [&](const std::string& platform,
                             const std::string&,
                             const crossdesk::HttpProxyRoute&,
                             crossdesk::UpdateMirror,
                             std::optional<crossdesk::UpdateMirror>,
                             const std::atomic<bool>*) {
      ++manifest_calls;
      OfficialManifestCheck out{};
      out.status = OfficialManifestCheck::Status::UpdateAvailable;
      out.latest_version = "1.8.5-5";
      out.envelope = "signed-envelope-1.8.5-5";
      Artifact art{};
      art.platform = platform;
      art.version = "1.8.5-5";
      art.filename = "crossdeck.deb";
      art.sha256 = std::string(64, 'b');
      art.size = 16;
      out.artifact = art;
      return out;
    };
    ops.download_package = [](const Artifact&, const std::filesystem::path& dst,
                              std::atomic<int>& progress,
                              const std::atomic<bool>&,
                              const crossdesk::HttpProxyRoute&,
                              crossdesk::UpdateMirror,
                              std::optional<crossdesk::UpdateMirror>) {
      std::ofstream out(dst, std::ios::binary | std::ios::trunc);
      out << "remote-pkg";
      progress = 100;
    };

    Controller controller(g_test_root / "cache", std::move(ops));
    const std::string envelope = "signed-envelope-1.8.5-5";
    Controller::AutomaticUpdate auto_opts{};
    auto_opts.download = true;
    auto_opts.install = false;
    auto_opts.idle = false;

    controller.ScheduleAutomatic(
        &envelope, auto_opts, []() { return crossdesk::HttpProxyRoute{}; });
    ok &= Expect(
        bg_started_fut.wait_for(std::chrono::seconds(5)) ==
            std::future_status::ready,
        "background download worker must start");
    ok &= Expect(controller.downloading_in_background() && controller.busy(),
                 "controller must report downloading_in_background() == true");

    // StartRemoteUpdate (check_only = false) must still be rejected during
    // background download to avoid racing on cache_/updates/package.
    ok &= Expect(!controller.StartRemoteUpdate(RemoteUpdateRequest{}),
                 "StartRemoteUpdate must be rejected during background download");

    // CheckRemoteUpdate (check_only = true) must succeed without disturbing
    // the background download.
    ok &= Expect(controller.CheckRemoteUpdate(RemoteUpdateRequest{}),
                 "CheckRemoteUpdate must succeed during background download");
    ok &= Expect(controller.downloading_in_background(),
                 "background download must remain active after CheckRemoteUpdate");

    // Wait for CheckRemoteUpdate async completion.
    bool check_completed = false;
    for (int i = 0; i < 200; ++i) {
      controller.PollRemoteUpdate();
      const auto rsnap = controller.RemoteSnapshot();
      if (rsnap.state == RemoteUpdateState::Available) {
        ok &= Expect(rsnap.target_version == "1.8.5-5" &&
                         rsnap.current_version == "1.8.5-4" &&
                         rsnap.error_code.empty(),
                     "CheckRemoteUpdate must publish Available 1.8.5-5");
        check_completed = true;
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ok &= Expect(check_completed && manifest_calls.load() == 1,
                 "CheckRemoteUpdate must complete cleanly while background download runs");

    // Release background download and verify it finishes to State::Downloaded.
    bg_release.set_value();
    bool bg_finished = false;
    for (int i = 0; i < 200; ++i) {
      controller.Poll();
      if (controller.state() == Controller::State::Downloaded) {
        bg_finished = true;
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ok &= Expect(bg_finished && !controller.busy(),
                 "background download must complete cleanly to State::Downloaded");

    // ManualInstall in progress must block even check_only.
    std::promise<void> manual_started;
    auto manual_started_fut = manual_started.get_future();
    std::promise<void> manual_release;
    auto manual_release_fut = manual_release.get_future().share();
    ResetDownloadGate(&manual_started, manual_release_fut);

    // Clear cached package so ManualInstall enters DownloadPackage and blocks.
    std::filesystem::remove_all(g_test_root / "cache" / "updates", ec);
    Controller manual_controller(g_test_root / "cache-manual",
                                 Controller::RemoteOps{
                                     []() {
                                       return RemoteUpdateCapability{true, false,
                                                                     true, ""};
                                     },
                                     []() { return std::string("1.8.5-4"); },
                                     []() { return std::string("linux-amd64"); },
                                     []() { return false; },
                                     [](const std::string&, const std::string&,
                                        const crossdesk::HttpProxyRoute&,
                                        crossdesk::UpdateMirror,
                                        std::optional<crossdesk::UpdateMirror>,
                                        const std::atomic<bool>*) {
                                       OfficialManifestCheck out{};
                                       out.status =
                                           OfficialManifestCheck::Status::UpToDate;
                                       out.latest_version = "1.8.5-4";
                                       return out;
                                     },
                                     nullptr,
                                     nullptr,
                                     nullptr,
                                     nullptr,
                                     nullptr,
                                     nullptr,
                                     nullptr,
                                 });
    manual_controller.Start(envelope);
    ok &= Expect(
        manual_started_fut.wait_for(std::chrono::seconds(5)) ==
            std::future_status::ready,
        "manual install download must start");
    ok &= Expect(manual_controller.busy() &&
                     !manual_controller.downloading_in_background(),
                 "manual install must be busy() and not downloading_in_background()");
    ok &= Expect(!manual_controller.CheckRemoteUpdate(RemoteUpdateRequest{}),
                 "CheckRemoteUpdate must be rejected during manual install");
    manual_controller.Cancel();
    manual_release.set_value();
    ResetDownloadGate(nullptr, {});
  }

  std::filesystem::remove_all(g_test_root, ec);
  return ok ? 0 : 1;
}
