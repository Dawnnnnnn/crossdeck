#include "updater/update_core.h"
#include "updater/update_platform.h"
#include "platform/single_instance.h"

#include <nlohmann/json.hpp>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <future>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#pragma comment(linker, "/subsystem:windows /entry:mainCRTStartup")
#endif

namespace crossdesk::updater {
namespace {
struct Request {
  fs::path application;
  Artifact artifact;
  std::vector<std::string> restart_arguments;
};
Request ReadRequest(const fs::path& job) {
  const auto request = nlohmann::json::parse(ReadText(job / "request.json"));
  const auto application = fs::u8path(request.at("application").get<std::string>());
  if (!SupportedInstallation(application)) throw std::runtime_error("Invalid installation destination");
  const auto artifact = VerifyEnvelope(request.at("envelope").get<std::string>(), PublicKey(),
                                       PlatformKey(application), BuildVersion());
  return {application, artifact,
          request.value("restart_arguments", std::vector<std::string>{})};
}

void WaitForCommit(const fs::path& job, const char* marker = "commit") {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(120);
  while (true) {
    if (fs::exists(job / "cancel"))
      throw std::runtime_error("Update cancelled before application exit");
    if (fs::exists(job / marker)) return;
    if (std::chrono::steady_clock::now() >= deadline)
      throw std::runtime_error("Application did not confirm update installation");
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
}

int Install(const fs::path& job) {
  if (!IsPrivileged()) return 2;
  fs::path stage;
#ifdef _WIN32
  int result = 1;
  bool restore_services = true;
#else
  auto result = InstallResult::kNotStarted;
#endif
  try {
    const auto request = ReadRequest(job);
    stage = PrivateDirectory();
    const auto package = stage / request.artifact.filename;
#ifndef _WIN32
    std::optional<MaintenanceLock> maintenance;
#endif
    ExecuteInstall({
        [&] {
          // A privileged installer never executes the caller's writable file.
          // Copy into private storage, then verify the exact copy being installed.
          CopyPackage(job / request.artifact.filename, package, request.artifact);
        },
        [&] {
#ifndef _WIN32
          // Authorization and staging finish while the GUI can still service
          // the remote connection. An empty directory publishes readiness
          // atomically without writing through a caller-controlled file.
          if (fs::exists(job / "cancel"))
            throw std::runtime_error("Update cancelled before application exit");
          maintenance.emplace(request.application);
          if (!fs::create_directory(job / "ready"))
            throw std::runtime_error("Update readiness was already published");
          WaitForCommit(job, "coordinator-ready");
          if (!fs::exists(job / "commit"))
            throw std::runtime_error("Application did not commit the update");
#endif
          WaitForApplicationExit(request.application);
        },
        [&] {
#ifdef _WIN32
          InstallPackage(package, request.application);
#else
          // No exception after this point can imply that the old files are intact.
          result = InstallResult::kRepairRequired;
          result = InstallPackage(package, request.application, request.artifact);
#endif
        }});
#ifdef _WIN32
    result = 0;
  } catch (const FileInstallFailure& error) {
    std::cerr << error.what() << '\n';
    result = error.exit_code;
    restore_services = result != FileInstallFailure::restore_failed;
  } catch (const ServiceUpgradeIncomplete& error) {
    std::cerr << error.what() << '\n';
    result = ServiceUpgradeIncomplete::exit_code;
#endif
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
  }
#ifdef _WIN32
  if (restore_services) RestoreServices();
#endif
  if (!stage.empty()) {
    std::error_code ignored;
    fs::remove_all(stage, ignored);
  }
  return static_cast<int>(result);
}

int Coordinate(const fs::path& job) {
  fs::path application;
  std::vector<std::string> restart_arguments;
  bool committed = false;
  bool success = false;
  bool can_restart = false;
  std::string error;
  platform::SingleInstanceGuard client;
  platform::SingleInstanceGuard launcher;
#ifdef _WIN32
  std::unique_ptr<MaintenanceLock> maintenance;
#else
  std::future<int> elevated;
  bool installation_requested = false;
#endif
  try {
    const auto request = ReadRequest(job);
    application = request.application;
    restart_arguments = request.restart_arguments;
    auto pinned = PinHelper(ExecutablePath());
    {
#ifdef _WIN32
      maintenance = std::make_unique<MaintenanceLock>(application);
#endif
      VerifyPackage(job / request.artifact.filename, request.artifact);
#ifdef _WIN32
      WriteText(job / "ready", "ready\n");
      WaitForCommit(job);
      committed = true;
#else
      // The root-owned helper publishes ready only after authorization and
      // verification of its private package copy, then waits for the GUI's
      // commit before touching the installation.
      elevated = std::async(std::launch::async, RunElevated, HelperPath(application), job);
      while (!fs::exists(job / "commit")) {
        if (elevated.wait_for(std::chrono::milliseconds(100)) == std::future_status::ready)
          throw std::runtime_error("Update preparation failed or authorization was cancelled (code " +
                                   std::to_string(elevated.get()) + ")");
      }
      committed = true;
#endif
      const auto exit_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(45);
      while (true) {
        std::string lease_error;
        const auto client_result = client.TryAcquire(platform::InstanceRole::kClient, lease_error);
        const auto launcher_result = launcher.TryAcquire(platform::InstanceRole::kLauncher, lease_error);
        if (client_result == platform::InstanceResult::kError ||
            launcher_result == platform::InstanceResult::kError)
          throw std::runtime_error("Cannot wait for application exit: " + lease_error);
        if (client_result == platform::InstanceResult::kAcquired &&
            launcher_result == platform::InstanceResult::kAcquired) break;
        if (std::chrono::steady_clock::now() >= exit_deadline)
          throw std::runtime_error("CrossDeck did not exit; no files were installed");
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
      }
#ifdef _WIN32
      can_restart = true;
      // This relocated copy is held read-only across UAC and installation.
      const int code = RunElevated(ExecutablePath(), job);
      if (code == FileInstallFailure::install_failed || code == FileInstallFailure::restore_failed)
        throw FileInstallFailure(code);
      if (code == ServiceUpgradeIncomplete::exit_code) throw ServiceUpgradeIncomplete(application);
      if (code != 0) throw std::runtime_error("Installation failed or authorization was cancelled (code " +
                                              std::to_string(code) + ")");
#else
      // Hold the initiating user's launch guards through the result receipt, even
      // after the privileged installer exits and releases the machine-wide lock.
      WriteText(job / "coordinator-ready", "ready\n");
      installation_requested = true;
      switch (static_cast<InstallResult>(elevated.get())) {
        case InstallResult::kInstalled:
          can_restart = true;
          break;
        case InstallResult::kNotStarted:
          can_restart = true;
          throw std::runtime_error("Installation did not start. Close other CrossDeck sessions, "
                                   "check disk space and retry.");
        case InstallResult::kVerifiedAfterFailure:
          can_restart = true;
          throw std::runtime_error("The update failed. The installed CrossDeck application passed "
                                   "verification. Retry the update or run the full installer.");
        default:
          throw std::runtime_error("Could not verify the CrossDeck installation.");
      }
#endif
      success = true;
    }
#ifdef _WIN32
  } catch (const FileInstallFailure& failure) {
    error = failure.what();
    // A partial rollback must be repaired before launching any installed binary.
    if (failure.exit_code == FileInstallFailure::restore_failed) can_restart = false;
#endif
  } catch (const std::exception& exception) { error = exception.what(); }
#ifndef _WIN32
  if (elevated.valid()) {
    try { WriteText(job / "cancel", "cancel\n"); } catch (const std::exception&) {}
    elevated.wait();
  }
  if (installation_requested && !can_restart)
    error += " Automatic restart was stopped. Reinstall CrossDeck using the full package for this system.";
#endif
  try {
    WriteText(job / "result.json", nlohmann::json{{"success", success}, {"error", error}}.dump(2));
  } catch (const std::exception&) {}
  client.Release();
  launcher.Release();
#ifdef _WIN32
  maintenance.reset();
#else
  if (installation_requested && !can_restart) {
    try { NotifyRepairRequired(error); } catch (const std::exception&) {}
  }
#endif
  if (committed && can_restart) {
    try {
      Restart(application, restart_arguments);
      if (success) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(90);
        while (!fs::exists(job / "started") && std::chrono::steady_clock::now() < deadline)
          std::this_thread::sleep_for(std::chrono::milliseconds(200));
        if (!fs::exists(job / "started")) {
          success = false;
          WriteText(job / "result.json", nlohmann::json{{"success", false},
              {"error", "Installation finished but the new application did not confirm startup. Open CrossDeck or run the installer manually."}}.dump(2));
        }
      }
    }
    catch (const std::exception& exception) {
      success = false;
      WriteText(job / "result.json", nlohmann::json{{"success", false},
          {"error", std::string("Could not restart CrossDeck: ") + exception.what()}}.dump(2));
    }
  }
  if (success) {
    // Keep request/result for diagnostics, remove the large download.
    std::error_code ignored;
    for (const auto& entry : fs::directory_iterator(job)) {
      if (entry.path().extension() == ".pkg" || entry.path().extension() == ".deb" ||
          (entry.path().extension() == ".exe" && entry.path() != ExecutablePath()))
        fs::remove(entry.path(), ignored);
    }
  }
  return success ? 0 : 1;
}

#ifdef _WIN32
struct ServiceUpdateOptions {
  fs::path job;
  fs::path application;
  UpdateMirror mirror = UpdateMirror::Auto;
  bool restart_interactive = false;
  std::uint32_t restart_session_id = 0xFFFFFFFFu;
};

bool ParseStrictUint32(std::string_view text, std::uint32_t* out) {
  if (!out || text.empty() || text.size() > 10) return false;
  std::uint64_t value = 0;
  for (char c : text) {
    if (c < '0' || c > '9') return false;
    value = value * 10 + static_cast<std::uint64_t>(c - '0');
    if (value > 0xFFFFFFFFULL) return false;
  }
  *out = static_cast<std::uint32_t>(value);
  return true;
}

bool ParseServiceUpdateArgs(const std::vector<std::string>& args,
                            ServiceUpdateOptions* options) {
  if (!options || args.size() < 4 || args.size() > 7 || args[1] != "--service-update") {
    return false;
  }
  ServiceUpdateOptions parsed;
  parsed.job = fs::u8path(args[2]);
  parsed.application = fs::u8path(args[3]);
  if (!parsed.job.is_absolute() || fs::is_symlink(parsed.job) || !fs::is_directory(parsed.job) ||
      !parsed.application.is_absolute() || fs::is_symlink(parsed.application)) {
    return false;
  }

  bool seen_mirror = false;
  bool seen_mode = false;
  bool seen_session = false;
  for (std::size_t i = 4; i < args.size(); ++i) {
    const std::string_view arg(args[i]);
    constexpr std::string_view kMirrorPrefix = "--mirror=";
    constexpr std::string_view kModePrefix = "--restart-mode=";
    constexpr std::string_view kSessionPrefix = "--restart-session=";
    if (arg.rfind(kMirrorPrefix, 0) == 0) {
      if (seen_mirror) return false;
      seen_mirror = true;
      const auto parsed_mirror = TryParseUpdateMirror(arg.substr(kMirrorPrefix.size()));
      if (!parsed_mirror) return false;
      parsed.mirror = *parsed_mirror;
    } else if (arg.rfind(kModePrefix, 0) == 0) {
      if (seen_mode) return false;
      seen_mode = true;
      const auto mode = arg.substr(kModePrefix.size());
      if (mode == "service") {
        parsed.restart_interactive = false;
      } else if (mode == "interactive") {
        parsed.restart_interactive = true;
      } else {
        return false;
      }
    } else if (arg.rfind(kSessionPrefix, 0) == 0) {
      if (seen_session) return false;
      seen_session = true;
      if (!ParseStrictUint32(arg.substr(kSessionPrefix.size()), &parsed.restart_session_id)) {
        return false;
      }
    } else {
      return false;
    }
  }
  *options = std::move(parsed);
  return true;
}

void WriteServiceUpdateStatus(const fs::path& job,
                              const std::string& stage,
                              int progress,
                              const std::string& current_version,
                              const std::string& target_version,
                              int estimated_restart_seconds,
                              const std::string& error_code = {},
                              const std::string& reason = {}) {
  try {
    const nlohmann::json payload = {
        {"stage", stage},
        {"progress", (std::max)(0, (std::min)(100, progress))},
        {"current_version", current_version},
        {"target_version", target_version},
        {"estimated_restart_seconds", (std::max)(0, estimated_restart_seconds)},
        {"error_code", error_code},
        {"reason", reason},
    };
    const fs::path temp = job / "status.json.tmp";
    const fs::path target = job / "status.json";
    WriteText(temp, payload.dump());
    MoveFileExW(temp.c_str(), target.c_str(),
                MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
  } catch (const std::exception&) {}
}

int ServiceUpdate(const ServiceUpdateOptions& options) {
  if (IsPrivileged()) {
    InitializeServiceUpdateLog();
  }
  const std::string current_version = CurrentUpdateVersion();
  LogServiceUpdateEvent(
      "INFO", "start",
      "ServiceUpdate invoked: current_version=" + current_version +
          ", mirror=" + std::string(UpdateMirrorToKey(options.mirror)) +
          ", restart_mode=" +
          (options.restart_interactive ? "interactive" : "service") +
          ", restart_session=" + std::to_string(options.restart_session_id) +
          ", application=" + PathUtf8(options.application));

  if (!IsPrivileged() || !OwnedJobDirectory(options.job) ||
      !SupportedInstallation(options.application)) {
    LogServiceUpdateEvent(
        "ERROR", "start",
        "ServiceUpdate rejected invalid privileges, job directory, or installation");
    if (IsPrivileged()) {
      WriteLastServiceUpdateResult(
          "", "start",
          "Invalid privileges, job directory, or installation", 2);
    }
    return 2;
  }

  std::string target_version;
  std::string active_stage = "start";
  int result = 1;
  bool service_stopped = false;
  bool restore_services = false;
  bool result_persisted = false;
  fs::path staged_package;
  fs::path partial_package;

  auto persist_final_result = [&](const std::string& stage,
                                  const std::string& err, int code) {
    if (result_persisted) return;
    result_persisted = true;
    LogServiceUpdateEvent(
        code == 0 ? "INFO" : "ERROR", stage,
        "ServiceUpdate final result: exit_code=" + std::to_string(code) +
            ", target_version=" + target_version +
            (err.empty() ? std::string() : ", error=" + err));
    WriteLastServiceUpdateResult(target_version, stage, err, code);
  };

  try {
    auto pinned = PinHelper(ExecutablePath());
    active_stage = "lock";
    std::unique_ptr<MaintenanceLock> maintenance;
    try {
      maintenance = std::make_unique<MaintenanceLock>(options.application);
    } catch (const std::exception& lock_error) {
      LogServiceUpdateEvent("WARN", "lock", lock_error.what());
      WriteServiceUpdateStatus(options.job, "failed", 0, current_version, "", 0,
                               "already_running", lock_error.what());
      return 1;
    }

    const std::string platform = PlatformKey(options.application);
    if (platform.empty() || platform.find("portable") != std::string::npos) {
      const std::string err = "Unsupported Windows platform key";
      WriteServiceUpdateStatus(options.job, "failed", 0, current_version, "", 0,
                               "unsupported_platform", err);
      persist_final_result("checking", err, 1);
      return 1;
    }

    active_stage = "checking";
    LogServiceUpdateEvent("INFO", "checking",
                          "Checking official signed manifest for platform=" +
                              platform);
    WriteServiceUpdateStatus(options.job, "checking", 0, current_version, "", 0);
    if (fs::exists(options.job / "cancel")) {
      const std::string err = "Update cancelled before manifest check";
      WriteServiceUpdateStatus(options.job, "failed", 0, current_version, "", 0,
                               "cancelled", err);
      persist_final_result("cancelled", err, 1);
      return 1;
    }

    std::atomic<bool> cancel_flag{false};
    std::atomic<bool> watcher_stop{false};
    std::atomic<int> download_progress{0};
    std::atomic<bool> publish_download{false};

    std::thread watcher([&] {
      int last_published = -1;
      while (!watcher_stop.load()) {
        if (fs::exists(options.job / "cancel")) {
          cancel_flag.store(true);
        }
        if (publish_download.load()) {
          const int pct = (std::max)(0, (std::min)(99, download_progress.load()));
          if (pct != last_published) {
            last_published = pct;
            WriteServiceUpdateStatus(options.job, "downloading", pct, current_version,
                                     target_version, 0);
          }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
      }
    });

    struct WatcherJoiner {
      std::atomic<bool>& stop;
      std::thread& thread;
      ~WatcherJoiner() {
        stop.store(true);
        if (thread.joinable()) thread.join();
      }
    } watcher_guard{watcher_stop, watcher};

    // Zero-Trust: fetch strictly from hardcoded official channel + Ed25519 verify.
    const auto checked = FetchOfficialSignedUpdate(
        platform, current_version, {}, options.mirror, std::nullopt, &cancel_flag);
    if (cancel_flag.load()) {
      const std::string err = "Update cancelled";
      WriteServiceUpdateStatus(options.job, "failed", 0, current_version, "", 0,
                               "cancelled", err);
      persist_final_result("cancelled", err, 1);
      return 1;
    }
    if (checked.status == OfficialManifestCheck::Status::UpToDate) {
      target_version = checked.latest_version;
      WriteServiceUpdateStatus(options.job, "up_to_date", 100, current_version,
                               checked.latest_version, 0);
      WriteText(options.job / "result.json",
                nlohmann::json{{"success", true}, {"up_to_date", true},
                               {"version", checked.latest_version}}
                    .dump(2));
      persist_final_result("up_to_date", "", 0);
      return 0;
    }
    if (checked.status != OfficialManifestCheck::Status::UpdateAvailable ||
        !checked.artifact.has_value()) {
      const std::string err_code =
          checked.error_code.empty() ? "manifest_check_failed"
                                     : checked.error_code;
      const std::string err_msg =
          checked.error_message.empty() ? err_code : checked.error_message;
      WriteServiceUpdateStatus(options.job, "failed", 0, current_version, "", 0,
                               err_code, err_msg);
      persist_final_result("checking", err_msg, 1);
      return 1;
    }

    const Artifact artifact = *checked.artifact;
    target_version = artifact.version;
    staged_package = options.job / artifact.filename;
    partial_package = options.job / (artifact.filename + ".partial");

    active_stage = "downloading";
    LogServiceUpdateEvent("INFO", "downloading",
                          "Downloading package: target_version=" +
                              target_version + ", filename=" +
                              artifact.filename);
    WriteServiceUpdateStatus(options.job, "downloading", 0, current_version, target_version, 0);
    publish_download.store(true);
    DownloadPackage(artifact, partial_package, download_progress, cancel_flag, {},
                    options.mirror, checked.effective_mirror);
    publish_download.store(false);

    if (cancel_flag.load()) {
      const std::string err = "Update cancelled";
      WriteServiceUpdateStatus(options.job, "failed", 0, current_version, target_version, 0,
                               "cancelled", err);
      std::error_code ignored;
      fs::remove(partial_package, ignored);
      persist_final_result("cancelled", err, 1);
      return 1;
    }

    active_stage = "verifying";
    LogServiceUpdateEvent("INFO", "verifying",
                          "Verifying downloaded package SHA-256");
    WriteServiceUpdateStatus(options.job, "verifying", 100, current_version, target_version, 0);
    VerifyPackage(partial_package, artifact);
    if (!MoveFileExW(partial_package.c_str(), staged_package.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
      throw std::runtime_error("Cannot finalize verified service update package");
    }
    VerifyPackage(staged_package, artifact);

    if (cancel_flag.load() || fs::exists(options.job / "cancel")) {
      const std::string err = "Update cancelled before install";
      WriteServiceUpdateStatus(options.job, "failed", 0, current_version, target_version, 0,
                               "cancelled", err);
      std::error_code ignored;
      fs::remove(staged_package, ignored);
      persist_final_result("cancelled", err, 1);
      return 1;
    }

    // Stop watcher before restart grace so status writes remain strictly ordered.
    watcher_stop.store(true);
    if (watcher.joinable()) watcher.join();

    // Probe interactive GUI presence on the active unlocked console BEFORE
    // publishing `restarting` or signaling shutdown, so we know whether to
    // restore the user's GUI window after installation completes.
    std::uint32_t detected_console_session = 0xFFFFFFFFu;
    const bool had_unlocked_gui = HasUnlockedInteractiveApplication(
        options.application, &detected_console_session);
    const std::uint32_t relaunch_session_id =
        (options.restart_session_id != 0 &&
         options.restart_session_id != 0xFFFFFFFFu)
            ? options.restart_session_id
            : detected_console_session;
    LogServiceUpdateEvent(
        "INFO", "restarting",
        "Pre-shutdown interactive GUI probe: restart_mode_interactive=" +
            std::string(options.restart_interactive ? "true" : "false") +
            ", had_unlocked_gui=" + (had_unlocked_gui ? "true" : "false") +
            ", detected_console_session=" +
            std::to_string(detected_console_session) +
            ", relaunch_session_id=" + std::to_string(relaunch_session_id));

    // Notify host so it can flush `restarting` to remote controllers before exit.
    active_stage = "restarting";
    WriteServiceUpdateStatus(options.job, "restarting", 100, current_version,
                             target_version, 30);
    const auto grace_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(3500);
    while (std::chrono::steady_clock::now() < grace_deadline) {
      if (fs::exists(options.job / "cancel")) {
        const std::string err = "Update cancelled before restart";
        WriteServiceUpdateStatus(options.job, "failed", 0, current_version, target_version, 0,
                                 "cancelled", err);
        std::error_code ignored;
        fs::remove(staged_package, ignored);
        persist_final_result("cancelled", err, 1);
        return 1;
      }
      if (fs::exists(options.job / "restart-acked")) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    WriteServiceUpdateStatus(options.job, "installing", 100, current_version,
                             target_version, 30);
    service_stopped = true;
    restore_services = true;
    active_stage = "wait_for_exit";
    WaitForApplicationExit(options.application, /*force_after_grace=*/true);
    active_stage = "install_package";
    InstallPackage(staged_package, options.application);

    std::error_code ignored;
    fs::remove(staged_package, ignored);
    staged_package.clear();
    maintenance.reset();

    active_stage = "completed";
    result = 0;
    // Persist the structured result BEFORE starting CrossDeckService so the
    // service observes it cleanly on startup without racing.
    persist_final_result("completed", "", 0);

    RestoreServices();
    restore_services = false;

    std::uint32_t current_session = 0xFFFFFFFFu;
    const bool locked_now = IsTargetInteractiveSessionLocked(
        relaunch_session_id, &current_session);
    if (ShouldRelaunchInteractiveGuiAfterServiceUpdate(
            options.restart_interactive, had_unlocked_gui, locked_now)) {
      const bool launched = LaunchApplicationInConsoleSession(
          options.application, relaunch_session_id);
      LogServiceUpdateEvent(
          launched ? "INFO" : "WARN", "relaunch",
          "Post-install interactive GUI launch: launched=" +
              std::string(launched ? "true" : "false") +
              ", target_session=" + std::to_string(current_session) +
              ", preferred_session=" + std::to_string(relaunch_session_id));
    } else {
      LogServiceUpdateEvent(
          "INFO", "relaunch",
          "Skipped post-install interactive GUI launch: restart_interactive=" +
              std::string(options.restart_interactive ? "true" : "false") +
              ", had_unlocked_gui=" + (had_unlocked_gui ? "true" : "false") +
              ", locked_now=" + (locked_now ? "true" : "false") +
              ", session=" + std::to_string(current_session));
    }

    WriteServiceUpdateStatus(options.job, "idle", 100, target_version, target_version, 0);
    try {
      WriteText(options.job / "result.json",
                nlohmann::json{{"success", true}, {"target_version", target_version}}.dump(2));
    } catch (const std::exception&) {}
  } catch (const FileInstallFailure& error) {
    std::cerr << error.what() << '\n';
    result = error.exit_code;
    restore_services = service_stopped && (result != FileInstallFailure::restore_failed);
    WriteServiceUpdateStatus(options.job, "failed", 0, current_version, target_version, 0,
                             result == FileInstallFailure::restore_failed ? "restore_failed"
                                                                          : "install_failed",
                             error.what());
    persist_final_result(active_stage, error.what(), result);
  } catch (const ServiceUpgradeIncomplete& error) {
    std::cerr << error.what() << '\n';
    result = ServiceUpgradeIncomplete::exit_code;
    restore_services = service_stopped;
    WriteServiceUpdateStatus(options.job, "failed", 0, current_version, target_version, 0,
                             "service_upgrade_incomplete", error.what());
    persist_final_result(active_stage, error.what(), result);
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    restore_services = service_stopped;
    const std::string msg = error.what();
    const std::string code =
        msg.find("cancelled") != std::string::npos ? "cancelled"
        : msg.find("verification") != std::string::npos ? "verification_failed"
                                                        : "service_update_failed";
    WriteServiceUpdateStatus(options.job, "failed", 0, current_version, target_version, 0,
                             code, msg);
    persist_final_result(active_stage, msg, result);
  }

  std::error_code ignored;
  if (!partial_package.empty()) fs::remove(partial_package, ignored);
  if (!staged_package.empty()) fs::remove(staged_package, ignored);
  if (restore_services) RestoreServices();
  return result;
}
#endif
}  // namespace
}  // namespace crossdesk::updater

int main(int argc, char** argv) {
  using namespace crossdesk::updater;
  try {
    std::vector<std::string> args;
#ifdef _WIN32
    int count = 0;
    auto wide = CommandLineToArgvW(GetCommandLineW(), &count);
    if (!wide) return 2;
    for (int i = 0; i < count; ++i) args.push_back(fs::path(wide[i]).u8string());
    LocalFree(wide);
    (void)argc; (void)argv;
    if (args.size() >= 4 && args[1] == "--service-update") {
      ServiceUpdateOptions options;
      if (!ParseServiceUpdateArgs(args, &options)) return 2;
      return ServiceUpdate(options);
    }
#else
    for (int i = 0; i < argc; ++i) args.emplace_back(argv[i]);
#endif
    if (args.size() != 3) return 2;
    const auto job = fs::u8path(args[2]);
    if (!job.is_absolute() || fs::is_symlink(job) || !fs::is_directory(job)) return 2;
    if (args[1] == "--install") return Install(job);
    if (args[1] == "--coordinate" && OwnedJobDirectory(job)) return Coordinate(job);
  } catch (const std::exception& error) { std::cerr << error.what() << '\n'; }
  return 2;
}
