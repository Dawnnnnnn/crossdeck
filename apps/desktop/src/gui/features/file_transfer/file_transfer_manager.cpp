#include "features/file_transfer/file_transfer_manager.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <bounded_json.h>
#include <algorithm>
#include <limits>
#include <random>
#include <string_view>
#include <thread>
#include <unordered_set>

#include "filesystem_utf8.h"
#include "drop_directory.h"
#include "rd_log.h"
#include "runtime/gui_runtime.h"

namespace crossdesk {

FileTransferManager::FileTransferManager(GuiRuntime& owner)
    : owner_(owner), browser_(
        [this](const auto& remote, const auto& message) { return SendBrowser(remote, message); },
        [this](const auto& remote, const auto& path, uint32_t id, const std::string& transfer_id, bool requested_by_peer) {
          if (!BrowserConnected(remote)) return false;
          auto props = owner_.FindRemoteSession(remote);
          if (ProcessSelectedFile(path, props, owner_.file_label_, remote, id, transfer_id, requested_by_peer))
            return true;
          if (!requested_by_peer || transfer_id.empty()) {
            const auto cancel = EncodeFileCancel(id, 0);
            SendBrowserFrame(remote, cancel.data(), cancel.size(), owner_.file_label_);
          }
          return false;
        },
        [this](const auto& remote, uint32_t id, const auto& directory) {
          // Controller sessions must only reserve files through grant-verified named reservations.
          if (owner_.FindRemoteSession(remote)) return false;
          return ReserveFile(remote, id, directory, {});
        },
        [this](const auto& remote, uint32_t id) {
          if (!BrowserConnected(remote)) return false;
          for (const auto& info : BrowserTransfers(remote))
            if (!info.receiving && info.file_id == id) return CancelSend(id);
          return false;
        },
#ifdef __OHOS__
        {},
#else
        DropDirectoryAtPoint,
#endif
        [this](const auto& remote, const auto& message) { ObserveTransfer(remote, message); },
#ifdef __OHOS__
        {},
#else
        DragFilesAtPoint,
#endif
        [this](const auto& remote, uint32_t id, const auto& directory, const auto& name) {
          return ReserveFile(remote, id, directory, name);
        }),
      writer_([this] { WriteIncoming(); }) {}
FileTransferManager::~FileTransferManager() { Shutdown(); }

void FileTransferManager::EnsureDirectoryStoreLoaded() {
  std::lock_guard lock(directory_store_init_mutex_);
  if (directory_store_loaded_) return;
  std::filesystem::path cache_dir;
  if (owner_.path_manager_) {
    cache_dir = owner_.path_manager_->GetCachePath();
  } else if (!owner_.cache_path_.empty()) {
    cache_dir = PathFromUtf8(owner_.cache_path_);
  }
  if (cache_dir.empty()) return;
  directory_store_loaded_ = true;
  if (!directory_store_.Load(cache_dir / FileBrowserDirectoryStore::kFileName)) {
    LOG_WARN("FileTransferManager: failed to load remembered browser directories; using defaults");
  }
}

std::string FileTransferManager::BrowserDeviceKey(const std::string& remote) const {
  if (auto props = owner_.FindRemoteSession(remote)) {
    if (!props->device_preference_key_.empty()) return props->device_preference_key_;
    if (!props->DeviceRecordId().empty()) return props->DeviceRecordId();
  }
  return remote;
}

std::string FileTransferManager::ResolveInitialLocalDirectory(const std::string& remote) {
  EnsureDirectoryStoreLoaded();
  return directory_store_.ResolveInitialLocalDirectory(BrowserDeviceKey(remote));
}

std::string FileTransferManager::ResolveInitialRemoteDirectory(const std::string& remote) {
  EnsureDirectoryStoreLoaded();
  return directory_store_.ResolveInitialRemoteDirectory(BrowserDeviceKey(remote));
}

void FileTransferManager::RememberBrowserDirectory(const std::string& remote,
                                                   bool is_remote,
                                                   const std::string& path) {
  EnsureDirectoryStoreLoaded();
  directory_store_.RememberDirectory(BrowserDeviceKey(remote), is_remote, path);
}

void FileTransferManager::ClearRememberedBrowserDirectory(const std::string& remote,
                                                          bool is_remote) {
  EnsureDirectoryStoreLoaded();
  directory_store_.ClearDirectory(BrowserDeviceKey(remote), is_remote);
}

std::string FileTransferManager::ResolveLastLocalDirectory() {
  EnsureDirectoryStoreLoaded();
  return directory_store_.ResolveLastLocalDirectory();
}

std::filesystem::path FileTransferManager::ResolveReceiveDirectory(
    const std::filesystem::path& default_directory) {
  const auto configured =
      owner_.config_center_ ? owner_.config_center_->GetFileTransferSavePath()
                            : std::string{};
  if (configured.empty()) return default_directory;

  const auto now = std::chrono::steady_clock::now();
  std::lock_guard lock(save_path_cache_mutex_);
  const bool same_path = (save_path_cache_.configured == configured);
  if (same_path &&
      now - save_path_cache_.checked_at < std::chrono::seconds(2)) {
    if (save_path_cache_.valid) {
      std::error_code ec;
      if (std::filesystem::is_directory(save_path_cache_.resolved, ec) && !ec) {
        return save_path_cache_.resolved;
      }
    } else {
      return default_directory;
    }
  }

  std::filesystem::path canonical;
  const bool writable = FileBrowserDirectoryStore::IsWritableLocalDirectory(
      PathFromUtf8(configured), &canonical);
  save_path_cache_.configured = configured;
  save_path_cache_.checked_at = now;
  save_path_cache_.valid = writable;
  if (writable) {
    save_path_cache_.resolved = canonical;
    return canonical;
  }

  save_path_cache_.resolved.clear();
  if (!same_path ||
      save_path_cache_.last_warn_at == std::chrono::steady_clock::time_point{} ||
      now - save_path_cache_.last_warn_at >= std::chrono::seconds(5)) {
    save_path_cache_.last_warn_at = now;
    LOG_WARN(
        "FileTransferManager: save path '{}' is unavailable or not writable; "
        "falling back to default directory '{}'",
        configured, PathToUtf8(default_directory));
  }
  return default_directory;
}

bool FileTransferManager::IsControllerReceiveAuthorized(const std::string& remote, uint32_t file_id) {
  if (!file_id) return false;
  std::lock_guard lock(authorized_receives_mutex_);
  return authorized_controller_receives_.count({remote, file_id}) != 0;
}

void FileTransferManager::AuthorizeControllerReceive(const std::string& remote, uint32_t file_id) {
  if (!file_id) return;
  std::lock_guard lock(authorized_receives_mutex_);
  if (authorized_controller_receives_.size() < 8192)
    authorized_controller_receives_.emplace(remote, file_id);
}

void FileTransferManager::RevokeControllerReceive(const std::string& remote, uint32_t file_id) {
  if (!file_id) return;
  std::lock_guard lock(authorized_receives_mutex_);
  authorized_controller_receives_.erase({remote, file_id});
}

void FileTransferManager::ClearControllerReceives(const std::string& remote) {
  std::lock_guard lock(authorized_receives_mutex_);
  if (remote.empty()) {
    authorized_controller_receives_.clear();
  } else {
    std::erase_if(authorized_controller_receives_,
                  [&](const auto& entry) { return entry.first == remote; });
  }
}

bool FileTransferManager::ReserveFile(const std::string& remote, uint32_t id,
                                      const std::filesystem::path& directory, const std::string& name) {
  if (!BrowserConnected(remote) || !id) return false;
  const auto props = owner_.FindRemoteSession(remote);
  if (props && name.empty()) return false;
  std::shared_ptr<PeerEventHandler> events;
  { std::lock_guard lock(browser_mutex_); events = browser_peers_[remote]; }
  const auto receiver = ReceiverFor(events.get(), remote, nullptr, nullptr, id, true);
  if (!receiver) return false;
  if (props) AuthorizeControllerReceive(remote, id);
  if (!receiver->ReserveDirectory(id, directory, name)) {
    if (props) RevokeControllerReceive(remote, id);
    return false;
  }
  {
    std::lock_guard lock(reserved_dirs_mutex_);
    if (reserved_directories_.size() < 8192) {
      reserved_directories_[{remote, id}] = directory;
    }
  }
  return true;
}

std::filesystem::path FileTransferManager::LookupReservedDirectory(
    const std::string& remote, uint32_t file_id) {
  if (remote.empty() || !file_id) return {};
  std::lock_guard lock(reserved_dirs_mutex_);
  const auto it = reserved_directories_.find({remote, file_id});
  return it != reserved_directories_.end() ? it->second : std::filesystem::path{};
}

void FileTransferManager::ClearReservedDirectory(const std::string& remote,
                                                 uint32_t file_id) {
  if (remote.empty() || !file_id) return;
  std::lock_guard lock(reserved_dirs_mutex_);
  reserved_directories_.erase({remote, file_id});
}

void FileTransferManager::ClearReservedDirectories(const std::string& remote) {
  std::lock_guard lock(reserved_dirs_mutex_);
  if (remote.empty()) {
    reserved_directories_.clear();
  } else {
    std::erase_if(reserved_directories_,
                  [&](const auto& entry) { return entry.first.first == remote; });
  }
}

FileTransferManager::ResumeProbeResult FileTransferManager::QueryResumeCheckpoint(
    const std::string& remote, PeerEventHandler* handler, uint32_t file_id,
    const std::string& file_name, uint64_t file_size) {
  if (stopping_ || remote.empty() || !handler || !file_id || file_name.empty() ||
      file_size <= kFileChunkSize || !BrowserConnected(remote)) {
    return {};
  }
  const std::string query_id =
      "rq-" + std::to_string(next_resume_query_id_.fetch_add(1, std::memory_order_relaxed));
  auto pending = std::make_shared<PendingResumeQuery>();
  pending->remote = remote;
  pending->handler = handler;
  {
    std::lock_guard lock(resume_queries_mutex_);
    if (stopping_ || pending_resume_queries_.size() >= 1024) return {};
    pending_resume_queries_.emplace(query_id, pending);
  }
  const bool sent = SendBrowser(
      remote,
      {{"type", "file_browser"},
       {"version", 1},
       {"op", "resume_query"},
       {"id", query_id},
       {"file_id", file_id},
       {"file_name", file_name},
       {"total_size", file_size}},
      handler);
  if (!sent) {
    std::lock_guard lock(resume_queries_mutex_);
    pending_resume_queries_.erase(query_id);
    return {};
  }
  ResumeProbeResult result;
  {
    std::unique_lock lk(pending->mutex);
    pending->cv.wait_for(lk, std::chrono::milliseconds(250), [&] {
      return stopping_.load() || pending->done;
    });
    if (pending->done) result = pending->result;
  }
  {
    std::lock_guard lock(resume_queries_mutex_);
    pending_resume_queries_.erase(query_id);
  }
  return result;
}

void FileTransferManager::CompleteResumeQuery(const std::string& query_id,
                                              const std::string& remote,
                                              PeerEventHandler* handler,
                                              uint64_t resume_offset,
                                              std::string tail_sha256) {
  std::shared_ptr<PendingResumeQuery> pending;
  {
    std::lock_guard lock(resume_queries_mutex_);
    const auto it = pending_resume_queries_.find(query_id);
    if (it == pending_resume_queries_.end()) return;
    if (it->second->remote != remote || it->second->handler != handler) return;
    pending = it->second;
  }
  {
    std::lock_guard lk(pending->mutex);
    if (!pending->done) {
      pending->result.resume_offset = resume_offset;
      pending->result.tail_sha256 = std::move(tail_sha256);
      pending->done = true;
    }
  }
  pending->cv.notify_one();
}

void FileTransferManager::CancelPendingResumeQueries(PeerEventHandler* handler,
                                                     const std::string& remote) {
  std::vector<std::shared_ptr<PendingResumeQuery>> cancelled;
  {
    std::lock_guard lock(resume_queries_mutex_);
    for (auto it = pending_resume_queries_.begin(); it != pending_resume_queries_.end();) {
      const bool match_handler = !handler || it->second->handler == handler;
      const bool match_remote = remote.empty() || it->second->remote == remote;
      if (match_handler && match_remote) {
        cancelled.push_back(it->second);
        it = pending_resume_queries_.erase(it);
      } else {
        ++it;
      }
    }
  }
  for (const auto& q : cancelled) {
    {
      std::lock_guard lk(q->mutex);
      q->done = true;
    }
    q->cv.notify_one();
  }
}

void FileTransferManager::Shutdown() {
  browser_.Stop();
  ClearControllerReceives();
  ClearReservedDirectories();
  std::vector<std::future<void>> workers;
  {
    std::lock_guard lock(workers_mutex_);
    stopping_ = true;
    workers.swap(workers_);
  }
  CancelPendingResumeQueries();
  {
    std::lock_guard lock(incoming_mutex_);
    incoming_.clear();
    incoming_bytes_ = 0;
  }
  incoming_ready_.notify_one();
  if (writer_.joinable()) writer_.join();
  {
    std::lock_guard lock(conflict_mutex_);
    pending_conflicts_.clear();
    active_conflict_existing_.clear();
    completed_conflicts_.clear();
  }
  {
    std::lock_guard lock(sessions_mutex_);
    for (auto& [id, sender] : senders_) sender.session->Cancel();
    for (auto& [handler, peers] : receivers_)
      for (auto& [id, receiver] : peers) receiver.session->Cancel();
    receivers_.clear();
  }
  wake_.notify_all();
  for (auto& worker : workers) worker.wait();
}

FileTransferManager::FileTransferState& FileTransferManager::global_state() { return global_state_; }
FileTransferManager::FileTransferState& FileTransferManager::received_state() { return received_state_; }
FileTransferManager::FileTransferState& FileTransferManager::state_for(const std::shared_ptr<RemoteSession>& props) {
  return props ? props->file_transfer_ : global_state_;
}

bool FileTransferManager::ProcessSelectedFile(const std::string& path,
    const std::shared_ptr<RemoteSession>& props, const std::string& file_label,
    const std::string& remote_id, uint32_t file_id, const std::string& transfer_id,
    bool requested_by_peer) {
  // Never allow a controlled host to initiate reads from a controller session.
  if (props && requested_by_peer) return false;
  if (path.empty() || stopping_ || (props && (props->closing_ || props->view_only_))) return false;
  const auto file_path = PathFromUtf8(path);
  std::error_code ec;
  if (!std::filesystem::is_regular_file(file_path, ec)) return false;
  const auto size = std::filesystem::file_size(file_path, ec);
  if (ec) return false;
  auto& state = state_for(props);
  // Allocate once at enqueue time so queued and active notifications keep the
  // same identity, including repeated sends of the same path.
  const auto id = file_id ? file_id : file_transfer::Session::NextFileId();
  uint32_t parent_id = 0;
  if (!requested_by_peer && !transfer_id.empty()) {
    std::lock_guard lock(received_state_.file_transfer_list_mutex_);
    const auto batch = batches_.find(transfer_id);
    if (batch != batches_.end() && !batch->second.receiving && batch->second.remote_id == remote_id)
      parent_id = batch->second.file_id;
  }
  {
    std::lock_guard lock(state.file_transfer_list_mutex_);
    FileTransferState::FileTransferInfo info;
    info.parent_id = parent_id;
    info.notify_locally = !requested_by_peer;
    const auto name = file_path.filename().u8string();
    info.file_name.assign(name.begin(), name.end());
    info.remote_id = props ? props->remote_id_ : remote_id;
    info.file_path = file_path; info.file_size = size;
    info.file_id = id;
    info.status = FileTransferState::FileTransferStatus::Queued;
    state.file_transfer_list_.push_back(std::move(info));
  }
  {
    std::lock_guard lock(state.file_queue_mutex_);
    state.file_send_queue_.push({file_path, file_label, props ? props->remote_id_ : remote_id, id,
                                requested_by_peer ? transfer_id : std::string{}});
  }
  state.file_transfer_window_visible_ = true;
  ProcessQueue(props);
  return true;
}

void FileTransferManager::SetConflictPolicy(file_transfer::ConflictPolicy policy) {
  file_transfer::SetDefaultConflictPolicy(policy);
}

file_transfer::ConflictPolicy FileTransferManager::GetConflictPolicy() const {
  return file_transfer::GetDefaultConflictPolicy();
}

size_t FileTransferManager::ActiveSendCount(const std::shared_ptr<RemoteSession>& props) {
  const auto& state = state_for(props);
  std::lock_guard lock(workers_mutex_);
  const auto it = active_sends_by_state_.find(&state);
  return it != active_sends_by_state_.end() ? it->second : 0;
}

std::optional<FileTransferManager::PendingConflict>
FileTransferManager::NextPendingConflict(const std::string& remote) {
  std::lock_guard lock(conflict_mutex_);
  for (const auto& item : pending_conflicts_) {
    if (remote.empty() || item.remote_id == remote) return item;
  }
  return std::nullopt;
}

bool FileTransferManager::ResolveFileConflict(const std::string& remote,
                                              uint32_t wire_file_id,
                                              file_transfer::ConflictPolicy choice,
                                              bool remember_as_default) {
  if (remember_as_default) {
    file_transfer::SetDefaultConflictPolicy(choice);
  }
  std::optional<CompletedConflictRecord> completed;
  std::optional<ActiveConflictRecord> active;
  std::string matched_remote = remote;
  uint32_t matched_wire_id = wire_file_id;
  bool found = false;
  {
    std::lock_guard lock(conflict_mutex_);
    for (auto it = pending_conflicts_.begin(); it != pending_conflicts_.end(); ++it) {
      if ((remote.empty() || it->remote_id == remote) &&
          (wire_file_id == 0 || it->wire_file_id == wire_file_id)) {
        matched_remote = it->remote_id;
        matched_wire_id = it->wire_file_id;
        pending_conflicts_.erase(it);
        found = true;
        break;
      }
    }
    if (!matched_remote.empty() && matched_wire_id != 0) {
      const ConflictKey key{matched_remote, matched_wire_id};
      if (const auto done_it = completed_conflicts_.find(key);
          done_it != completed_conflicts_.end()) {
        completed = done_it->second;
        completed_conflicts_.erase(done_it);
      }
      if (const auto act_it = active_conflict_existing_.find(key);
          act_it != active_conflict_existing_.end()) {
        active = act_it->second;
        active_conflict_existing_.erase(act_it);
      }
    }
  }
  if (!found && !completed && !active) return false;

  if (!completed) {
    // Still transferring: override policy scoped to this receiver session.
    if (active && active->session_id != 0) {
      file_transfer::SetFileConflictPolicyOverride(
          file_transfer::SessionConflictScope(active->session_id),
          matched_wire_id, choice);
      return true;
    }
    return found;
  }

  // Already published with KeepBoth before the user clicked: apply post-hoc safely.
  std::error_code ec;
  if (choice == file_transfer::ConflictPolicy::KeepBoth) {
    return true;
  }
  if (choice == file_transfer::ConflictPolicy::Skip) {
    if (completed->published_path != completed->existing_path) {
      std::filesystem::remove(completed->published_path, ec);
    }
    return !ec;
  }
  if (choice == file_transfer::ConflictPolicy::Overwrite) {
    if (completed->published_path != completed->existing_path &&
        std::filesystem::exists(completed->published_path, ec)) {
#if defined(_WIN32)
      if (MoveFileExW(completed->published_path.c_str(),
                      completed->existing_path.c_str(),
                      MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0) {
        return true;
      }
      return false;
#else
      std::filesystem::rename(completed->published_path, completed->existing_path, ec);
      return !ec;
#endif
    }
    return true;
  }
  return false;
}

void FileTransferManager::ProcessQueue(std::shared_ptr<RemoteSession> props) {
  auto& state = state_for(props);
  std::vector<FileTransferState::QueuedFile> to_launch;
  {
    std::lock_guard workers_lock(workers_mutex_);
    if (stopping_) return;
    std::erase_if(workers_, [](auto& worker) {
      return worker.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
    });
    size_t& active_count = active_sends_by_state_[&state];
    while (active_count < kMaxConcurrentSendsPerSession) {
      FileTransferState::QueuedFile file;
      {
        std::lock_guard lock(state.file_queue_mutex_);
        if (state.file_send_queue_.empty()) break;
        file = std::move(state.file_send_queue_.front());
        state.file_send_queue_.pop();
      }
      ++active_count;
      state.file_sending_ = true;
      state.file_transfer_window_visible_ = true;
      to_launch.push_back(std::move(file));
    }
    if (active_count == 0) {
      active_sends_by_state_.erase(&state);
      state.file_sending_ = false;
      return;
    }
    for (auto& file : to_launch) {
      workers_.push_back(std::async(std::launch::async, [this, props, file = std::move(file)] {
        auto& state = state_for(props);
        const auto id = file.file_id;
        MiniRtcPeerPtr* peer;
        std::shared_ptr<PeerEventHandler> events;
        {
          std::shared_lock lock(owner_.remote_sessions_mutex_);
          events = props ? props->peer_events_ : owner_.ControllerEventsLocked(file.remote_id);
          peer = events ? events->BoundPeer(props ? props->peer_ : owner_.peer_) : nullptr;
        }
        auto session = std::make_shared<file_transfer::Session>(
            [this, peer, events, file, props](const char*, const char* data, size_t size) {
              if (!peer || !events || (props && (props->closing_ || props->view_only_)) ||
                  (!props && !owner_.IsAuthorizedController(file.remote_id))) return -1;
              auto callback = events->EnterCallback();
              if (!callback || !events->DataAllowed()) return -1;
              const auto wire_id = events->WireId(file.remote_id);
              const int result = PeerSendReliableDataFrameToPeer(
                  peer, data, size, file.file_label.c_str(), wire_id.data(), wire_id.size());
              return result == MiniRtcSendWouldBlock ? file_transfer::kRetryLater : result;
            }, file_transfer::Session::Progress{}, file_transfer::Options{false, false, 0, true});
        state.current_file_id_ = id;
        const auto started_at = std::chrono::steady_clock::now();
        auto last_rate_update = started_at;
        auto next_rate_update = started_at + std::chrono::seconds(1);
        uint64_t last_rate_bytes = 0;
        uint32_t last_rate_bps = 0;
        bool cancelled = false;
        {
          std::lock_guard lock(state.file_transfer_list_mutex_);
          for (auto& info : state.file_transfer_list_) {
            if (info.file_id == id) {
              cancelled = info.status == FileTransferState::FileTransferStatus::Cancelled;
              if (!cancelled) info.status = FileTransferState::FileTransferStatus::Sending;
              info.file_id = id; info.sent_bytes = 0;
              break;
            }
          }
        }
        const auto name = file.file_path.filename().u8string();
        const std::string name_utf8(name.begin(), name.end());
        ResumeProbeResult resume_probe;
        if (props && !cancelled && !stopping_ && peer && events && events->IsActive() &&
            !props->closing_ && !file.remote_id.empty()) {
          std::error_code sz_ec;
          const uint64_t disk_size = std::filesystem::file_size(file.file_path, sz_ec);
          if (!sz_ec && disk_size > kFileChunkSize) {
            resume_probe = QueryResumeCheckpoint(
                file.remote_id, events.get(), id, name_utf8, disk_size);
          }
        }
        bool started = false;
        {
          std::lock_guard lock(sessions_mutex_);
          const auto closed = disconnected_.find(events.get());
          const bool disconnected = closed != disconnected_.end() &&
              (closed->second.count("") || closed->second.count(file.remote_id));
          if (!cancelled && !stopping_ && peer && events && events->IsActive() && !disconnected &&
              (!props || !props->closing_) && !file.remote_id.empty()) {
            started = session->Start(file.file_path, name_utf8,
                                     file_transfer::Session::Clock::now(), id,
                                     resume_probe.resume_offset,
                                     resume_probe.tail_sha256);
            if (started) senders_.emplace(id, Sender{session, events, file.remote_id});
          }
        }
        uint64_t previous = UINT64_MAX;
        auto progress = file_transfer::SendState{id, 0, 0,
            cancelled ? file_transfer::Status::Cancelled : file_transfer::Status::Failed};
        if (!started && (cancelled || file.requested_transfer.empty()) && peer && events && (!props || !props->closing_) &&
            (props || owner_.IsAuthorizedController(file.remote_id))) {
          auto callback = events->EnterCallback();
          if (callback && events->DataAllowed()) {
            // A queued browser file already reserved a destination on the peer.
            // Release that reservation even though no data chunk was ever sent.
            const auto packet = EncodeFileCancel(id, 0);
            const auto wire_id = events->WireId(file.remote_id);
            PeerSendReliableDataFrameToPeer(peer, packet.data(), packet.size(),
                file.file_label.c_str(), wire_id.data(), wire_id.size());
          }
        }
        if (started) {
          do {
            {
              std::lock_guard lock(state.file_transfer_list_mutex_);
              for (const auto& info : state.file_transfer_list_) if (info.file_id == id) {
                cancelled = info.status == FileTransferState::FileTransferStatus::Cancelling;
                break;
              }
            }
            if (cancelled) session->CancelSend();
            else if (stopping_ || !events->IsActive() || (props && (props->closing_ || props->view_only_))) session->Cancel();
            const bool pumped = session->Pump();
            progress = session->Snapshot();
            const auto now = std::chrono::steady_clock::now();
            const bool rate_due = now >= next_rate_update;
            if (progress.acknowledged != previous || rate_due ||
                progress.status != file_transfer::Status::Sending) {
              UpdateProgress(state, progress, now, last_rate_bytes, last_rate_update, last_rate_bps);
              previous = progress.acknowledged;
              if (rate_due) next_rate_update = now + std::chrono::seconds(1);
            }
            if (progress.status != file_transfer::Status::Sending) break;
            if (!pumped) {
              std::unique_lock lock(wake_mutex_);
              wake_.wait_for(lock, std::chrono::milliseconds(5));
            }
          } while (true);
        }
        {
          std::lock_guard lock(sessions_mutex_);
          senders_.erase(id);
        }
        {
          std::lock_guard lock(state.file_transfer_list_mutex_);
          for (auto& info : state.file_transfer_list_) if (info.file_id == id) {
            const bool was_cancelled = progress.status == file_transfer::Status::Cancelled ||
                info.status == FileTransferState::FileTransferStatus::Cancelled ||
                info.status == FileTransferState::FileTransferStatus::Cancelling;
            info.status = progress.status == file_transfer::Status::Completed
                ? FileTransferState::FileTransferStatus::Completed
                : was_cancelled ? FileTransferState::FileTransferStatus::Cancelled
                                : FileTransferState::FileTransferStatus::Failed;
            info.receiver_at_limit = !was_cancelled &&
                std::string_view(progress.failure) == file_transfer::kIncomingLimitFailure;
            info.rate_bps = 0;
            if (info.status == FileTransferState::FileTransferStatus::Completed) info.sent_bytes = info.file_size;
            break;
          }
        }
        if (progress.status != file_transfer::Status::Completed) {
          if (!cancelled && progress.status == file_transfer::Status::Failed)
            LOG_WARN("File send failed: id={} reason={} acknowledged={} total={}", id,
                     started ? progress.failure : "start",
                     progress.acknowledged, progress.total);
          if (!file.requested_transfer.empty() && events && events->IsActive()) {
            SendBrowser(file.remote_id, {{"type", "file_browser"}, {"version", 1}, {"op", "file_result"},
                {"id", id}, {"file_id", id}, {"transfer_id", file.requested_transfer},
                {"status", cancelled || progress.status == file_transfer::Status::Cancelled ? "cancelled" : "failed"}}, events.get());
          }
        }
        {
          std::lock_guard workers_lock(workers_mutex_);
          size_t remaining_active = 0;
          if (const auto it = active_sends_by_state_.find(&state);
              it != active_sends_by_state_.end()) {
            if (it->second > 1) {
              remaining_active = --it->second;
            } else {
              active_sends_by_state_.erase(it);
              remaining_active = 0;
            }
          }
          bool queue_empty = true;
          {
            std::lock_guard queue_lock(state.file_queue_mutex_);
            queue_empty = state.file_send_queue_.empty();
          }
          state.file_sending_ = (remaining_active > 0 || !queue_empty);
          if (remaining_active == 0 && queue_empty) {
            if (progress.status != file_transfer::Status::Completed) {
              state.file_transfer_window_visible_ = false;
              state.file_sent_bytes_ = 0;
              state.file_total_bytes_ = 0;
              state.file_send_rate_bps_ = 0;
              state.current_file_id_ = 0;
            } else {
              state.file_transfer_window_visible_ = true;
            }
          }
        }
        // Advance the queue so newly freed concurrency slots are immediately filled.
        ProcessQueue(props);
      }));
    }
  }
}

void FileTransferManager::UpdateProgress(FileTransferState& state,
    const file_transfer::SendState& progress,
    std::chrono::steady_clock::time_point now,
    uint64_t& last_bytes,
    std::chrono::steady_clock::time_point& last_update,
    uint32_t& last_rate_bps) {
  const auto elapsed = now - last_update;
  if (elapsed >= std::chrono::seconds(1)) {
    const double seconds = std::chrono::duration<double>(elapsed).count();
    const auto bytes = progress.acknowledged >= last_bytes
        ? progress.acknowledged - last_bytes : 0;
    const double measured = bytes * 8.0 / seconds;
    last_rate_bps = static_cast<uint32_t>((std::min)(measured,
        static_cast<double>((std::numeric_limits<uint32_t>::max)())));
    last_bytes = progress.acknowledged;
    last_update = now;
  }
  {
    uint64_t agg_sent = 0, agg_total = 0;
    uint64_t agg_rate = 0;
    std::lock_guard lock(state.file_transfer_list_mutex_);
    for (auto& info : state.file_transfer_list_) {
      if (info.file_id == progress.id) {
        info.sent_bytes = progress.acknowledged;
        info.file_size = progress.total;
        info.rate_bps = last_rate_bps;
      }
      if (info.status == FileTransferState::FileTransferStatus::Sending) {
        agg_sent += info.sent_bytes;
        agg_total += info.file_size;
        agg_rate += info.rate_bps;
      }
    }
    state.file_sent_bytes_ = agg_sent;
    state.file_total_bytes_ = agg_total;
    state.file_send_rate_bps_ = static_cast<uint32_t>(
        (std::min<uint64_t>)(agg_rate, (std::numeric_limits<uint32_t>::max)()));
  }
}

bool FileTransferManager::CancelSend(uint32_t file_id) {
  using Status = FileTransferState::FileTransferStatus;
  const auto cancel = [file_id](FileTransferState& state) {
    std::lock_guard lock(state.file_transfer_list_mutex_);
    for (auto& info : state.file_transfer_list_) {
      if (info.file_id != file_id || info.receiving) continue;
      if (info.status != Status::Queued && info.status != Status::Sending) return false;
      info.status = info.status == Status::Queued ? Status::Cancelled : Status::Cancelling;
      info.rate_bps = 0;
      return true;
    }
    return false;
  };
  bool cancelled = cancel(global_state_);
  if (!cancelled) {
    std::shared_lock lock(owner_.remote_sessions_mutex_);
    for (const auto& [_, props] : owner_.remote_sessions_) {
      if (props && cancel(props->file_transfer_)) { cancelled = true; break; }
    }
  }
  if (cancelled) wake_.notify_all();
  return cancelled;
}

void FileTransferManager::HandleAck(const char* data, size_t size,
    PeerEventHandler* handler, const std::string& remote) {
  FileTransferAck ack{};
  if (!DecodeFileTransferAck(data, size, &ack)) return;
  std::shared_ptr<file_transfer::Session> session;
  {
    std::lock_guard lock(sessions_mutex_);
    const auto it = senders_.find(ack.file_id);
    if (it == senders_.end() || it->second.handler.get() != handler || it->second.remote != remote) return;
    session = it->second.session;
  }
  session->Ack(data, size);
  wake_.notify_all();
}

void FileTransferManager::UpdateReceiveProgress(
    const file_transfer::ReceiveState& progress,
    std::unordered_map<uint32_t, size_t>& notifications,
    const std::string& remote_id) {
  using Status = FileTransferState::FileTransferStatus;
  std::lock_guard lock(received_state_.file_transfer_list_mutex_);
  auto& files = received_state_.file_transfer_list_;
  auto found = notifications.find(progress.id);
  if (found == notifications.end()) {
    const auto reservation = reserved_rows_.find({remote_id, progress.id});
    if (reservation != reserved_rows_.end()) {
      found = notifications.emplace(progress.id, reservation->second).first;
      reserved_rows_.erase(reservation);
    }
  }
  if (found == notifications.end()) {
    FileTransferState::FileTransferInfo info;
    // Wire IDs can collide between peers or with outgoing transfers. Give each
    // reception a local notification identity from the same allocator as sends.
    info.file_id = file_transfer::Session::NextFileId();
    info.remote_id = remote_id;
    info.receiving = true;
    info.notify_locally = legacy_downloads_.erase({remote_id, progress.id}) != 0;
    info.wire_file_id = progress.id;
    found = notifications.emplace(progress.id, files.size()).first;
    files.push_back(std::move(info));
  }
  auto& info = files[found->second];
  receive_rate_samples_.try_emplace(info.file_id,
      ReceiveRateSample{std::chrono::steady_clock::now(), 0});
  if (!progress.name.empty()) info.file_name = progress.name;
  if (progress.total || !info.file_size) info.file_size = progress.total;
  info.sent_bytes = progress.received;
  switch (progress.status) {
    case file_transfer::ReceiveStatus::Receiving: info.status = Status::Receiving; break;
    case file_transfer::ReceiveStatus::Completed: info.status = Status::Completed; break;
    case file_transfer::ReceiveStatus::Failed:
      LOG_WARN("File receive failed: id={} reason={} received={} total={}", progress.id,
               progress.failure, progress.received, progress.total);
      info.receiver_at_limit = std::string_view(progress.failure) == file_transfer::kIncomingLimitFailure;
      info.status = Status::Failed;
      break;
    case file_transfer::ReceiveStatus::Cancelled: info.status = Status::Cancelled; break;
  }
  const ConflictKey conflict_key{remote_id, progress.id};
  if (progress.conflict_detected &&
      file_transfer::GetDefaultConflictPolicy() == file_transfer::ConflictPolicy::KeepBoth &&
      !progress.conflict_existing_path.empty()) {
    const auto target_dir = PathFromUtf8(progress.target_directory);
    const auto existing_path = PathFromUtf8(progress.conflict_existing_path);
    std::lock_guard conflict_lock(conflict_mutex_);
    if (progress.status == file_transfer::ReceiveStatus::Receiving) {
      const bool already_queued = std::any_of(
          pending_conflicts_.begin(), pending_conflicts_.end(),
          [&](const PendingConflict& item) {
            return item.remote_id == remote_id && item.wire_file_id == progress.id;
          });
      if (!already_queued && pending_conflicts_.size() < 32) {
        pending_conflicts_.push_back(
            {remote_id, progress.id, progress.name, target_dir, existing_path});
      }
      active_conflict_existing_[conflict_key] = {existing_path, progress.session_id};
    } else if (progress.status == file_transfer::ReceiveStatus::Completed &&
               !progress.skipped && !progress.final_path.empty()) {
      const auto published_path = PathFromUtf8(progress.final_path);
      if (published_path != existing_path) {
        const bool already_queued = std::any_of(
            pending_conflicts_.begin(), pending_conflicts_.end(),
            [&](const PendingConflict& item) {
              return item.remote_id == remote_id && item.wire_file_id == progress.id;
            });
        if (!already_queued && pending_conflicts_.size() < 32) {
          pending_conflicts_.push_back(
              {remote_id, progress.id, progress.name, target_dir, existing_path});
        }
        if (completed_conflicts_.size() >= 64) {
          completed_conflicts_.erase(completed_conflicts_.begin());
        }
        completed_conflicts_[conflict_key] = {published_path, existing_path};
      }
    }
  }
  if (info.status != Status::Receiving) {
    info.rate_bps = 0;
    receive_rate_samples_.erase(info.file_id);
    notifications.erase(found);
    RevokeControllerReceive(remote_id, progress.id);
    ClearReservedDirectory(remote_id, progress.id);
    std::lock_guard conflict_lock(conflict_mutex_);
    if (progress.status == file_transfer::ReceiveStatus::Completed) {
      if (const auto active_it = active_conflict_existing_.find(conflict_key);
          active_it != active_conflict_existing_.end()) {
        const auto published_path =
            progress.final_path.empty() ? std::filesystem::path{} : PathFromUtf8(progress.final_path);
        if (!progress.skipped && !published_path.empty() &&
            published_path != active_it->second.existing_path) {
          if (completed_conflicts_.size() >= 64) {
            completed_conflicts_.erase(completed_conflicts_.begin());
          }
          completed_conflicts_[conflict_key] = {published_path, active_it->second.existing_path};
        } else {
          std::erase_if(pending_conflicts_, [&](const PendingConflict& item) {
            return item.remote_id == remote_id && item.wire_file_id == progress.id;
          });
        }
        active_conflict_existing_.erase(active_it);
      }
    } else {
      std::erase_if(pending_conflicts_, [&](const PendingConflict& item) {
        return item.remote_id == remote_id && item.wire_file_id == progress.id;
      });
      active_conflict_existing_.erase(conflict_key);
      completed_conflicts_.erase(conflict_key);
    }
  }
}

std::shared_ptr<FileReceiver> FileTransferManager::ReceiverFor(
    PeerEventHandler* handler, const std::string& remote, std::filesystem::path* directory,
    std::shared_ptr<PeerEventHandler>* out_events, uint32_t file_id, bool for_reservation) {
  const auto props = owner_.FindRemoteSession(remote);
  MiniRtcPeerPtr* peer;
  std::shared_ptr<PeerEventHandler> events;
  {
    std::shared_lock lock(owner_.remote_sessions_mutex_);
    events = props ? props->peer_events_ : owner_.ControllerEventsLocked(remote);
    peer = events ? events->BoundPeer(props ? props->peer_ : owner_.peer_) : nullptr;
  }
  if (owner_.unattended_host_ || !peer || !events || events.get() != handler ||
      !events->DataAllowed() ||
      (props ? (props->closing_ || props->view_only_ ||
                !props->connection_established_.load(std::memory_order_acquire))
             : !owner_.IsAuthorizedController(remote))) {
    return {};
  }
  // Controller sessions must reject unsolicited incoming files from the remote host;
  // only file IDs explicitly reserved by a controller-initiated download grant may write to disk.
  if (props && !for_reservation && !IsControllerReceiveAuthorized(remote, file_id)) {
    LOG_WARN("FileTransferManager: rejected unsolicited incoming file on controller session (remote={}, file_id={})",
             remote, file_id);
    return {};
  }
  std::shared_ptr<FileReceiver> receiver;
  std::filesystem::path default_directory;
  {
    std::lock_guard lock(sessions_mutex_);
    const auto closed = disconnected_.find(handler);
    if (stopping_ || (closed != disconnected_.end() &&
        (closed->second.count("") || closed->second.count(remote)))) return {};
    auto& entry = receivers_[handler][remote];
    if (!entry.session) {
      entry.session = std::make_shared<FileReceiver>(); entry.handler = events;
      entry.default_directory = entry.session->OutputDir();
      // The transfer engine serializes progress callbacks for this receiver.
      entry.session->SetOnReceiveProgress(
          [this, remote, notifications = std::unordered_map<uint32_t, size_t>{}]
          (const file_transfer::ReceiveState& progress) mutable {
            UpdateReceiveProgress(progress, notifications, remote);
          });
      entry.session->SetOnSendAck([this, peer, events, remote, props](const FileTransferAck& ack) {
        if (!props && !owner_.IsAuthorizedController(remote)) return -1;
        auto callback = events->EnterCallback();
        if (!callback || !events->DataAllowed()) return -1;
        const auto bytes = EncodeFileTransferAck(ack);
        const auto wire_id = events->WireId(remote);
        const int result = PeerSendReliableDataFrameToPeer(
            peer, bytes.data(), bytes.size(), kFileFeedbackStream,
            wire_id.data(), wire_id.size());
        if (result != 0 && ack.flags == 1)
          LOG_WARN("File completion ACK not accepted: id={} result={}", uint32_t(ack.file_id), result);
        return result == MiniRtcSendWouldBlock ? file_transfer::kRetryLater : result;
      });
    }
    receiver = entry.session;
    default_directory = entry.default_directory;
  }
  if (directory) {
    *directory = ResolveReceiveDirectory(default_directory);
  }
  if (out_events) *out_events = std::move(events);
  return receiver;
}

void FileTransferManager::Receive(const char* data, size_t size,
    PeerEventHandler* handler, const std::string& remote) {
  if (!data || size < sizeof(FileChunkHeader) ||
      size > sizeof(FileChunkHeader) + UINT16_MAX + kFileChunkSize) return;
  FileChunkView chunk;
  if (!DecodeFileChunk(data, size, &chunk)) return;
  std::filesystem::path directory;
  std::shared_ptr<PeerEventHandler> events;
  auto receiver = ReceiverFor(handler, remote, &directory, &events, chunk.header.file_id);
  if (!receiver || !events) return;
  {
    std::lock_guard lock(incoming_mutex_);
    if (stopping_) return;
    if (incoming_bytes_ + size <= 48 * 1024 * 1024 && incoming_.size() < 2048) {
      incoming_.push_back({receiver, std::move(events), remote, std::move(directory), {data, data + size}});
      incoming_bytes_ += size;
      incoming_ready_.notify_one();
      return;
    }
  }
  // Several simultaneous transfers can exhaust the shared disk queue. Fail
  // this file explicitly and discard late chunks through its cancellation ID.
  const auto cancel = EncodeFileCancel(chunk.header.file_id, chunk.header.total_size);
  receiver->OnData(cancel.data(), cancel.size());
}

void FileTransferManager::WriteIncoming() {
  using Clock = std::chrono::steady_clock;
  auto next_poll = Clock::now() + std::chrono::seconds(1);
  for (;;) {
    IncomingChunk chunk;
    {
      std::unique_lock lock(incoming_mutex_);
      incoming_ready_.wait_until(lock, next_poll,
          [this] { return stopping_ || !incoming_.empty(); });
      if (stopping_) return;
      if (!incoming_.empty()) {
        chunk = std::move(incoming_.front());
        incoming_.pop_front();
        incoming_bytes_ -= chunk.bytes.size();
      }
    }
    if (chunk.receiver && chunk.events) {
      const auto props = owner_.FindRemoteSession(chunk.remote);
      const auto events = props ? props->peer_events_ : owner_.ControllerEvents(chunk.remote);
      if (!owner_.unattended_host_ && events && events == chunk.events &&
          events->DataAllowed() &&
          (props ? (!props->closing_ && !props->view_only_ &&
                    props->connection_established_.load(std::memory_order_acquire))
                 : owner_.IsAuthorizedController(chunk.remote))) {
        chunk.receiver->SetOutputDir(chunk.directory);
        chunk.receiver->OnData(chunk.bytes.data(), chunk.bytes.size());
      }
    }
    if (Clock::now() >= next_poll) {
      PollReceivers();
      next_poll = Clock::now() + std::chrono::seconds(1);
    }
  }
}

void FileTransferManager::Connected(PeerEventHandler* handler, const std::string& remote) {
  std::lock_guard lock(sessions_mutex_);
  if (remote.empty()) disconnected_.erase(handler);
  else if (const auto it = disconnected_.find(handler); it != disconnected_.end()) {
    it->second.erase(remote);
    if (it->second.empty()) disconnected_.erase(it);
  }
}

void FileTransferManager::Cancel(PeerEventHandler* handler, const std::string& remote) {
  std::unordered_set<std::string> affected_remotes;
  if (!remote.empty()) affected_remotes.insert(remote);
  {
    std::lock_guard lock(browser_mutex_);
    for (auto it = browser_peers_.begin(); it != browser_peers_.end();) {
      if ((handler == nullptr || it->second.get() == handler) &&
          (remote.empty() || it->first == remote)) {
        affected_remotes.insert(it->first);
        DisconnectBrowser(it->first);
        it = browser_peers_.erase(it);
      } else ++it;
    }
  }
  std::lock_guard lock(sessions_mutex_);
  if (handler) disconnected_[handler].insert(remote);
  for (auto& [id, sender] : senders_) {
    if ((handler == nullptr || sender.handler.get() == handler) &&
        (remote.empty() || sender.remote == remote)) {
      if (!sender.remote.empty()) affected_remotes.insert(sender.remote);
      sender.session->Cancel();
    }
  }
  if (handler == nullptr) {
    for (auto hit = receivers_.begin(); hit != receivers_.end();) {
      for (auto entry = hit->second.begin(); entry != hit->second.end();) {
        if (remote.empty() || entry->first == remote) {
          affected_remotes.insert(entry->first);
          ClearControllerReceives(entry->first);
          entry->second.session->Cancel();
          entry = hit->second.erase(entry);
        } else ++entry;
      }
      if (hit->second.empty()) hit = receivers_.erase(hit);
      else ++hit;
    }
  } else {
    const auto it = receivers_.find(handler);
    if (it != receivers_.end()) {
      for (auto entry = it->second.begin(); entry != it->second.end();) {
        if (remote.empty() || entry->first == remote) {
          affected_remotes.insert(entry->first);
          ClearControllerReceives(entry->first);
          entry->second.session->Cancel();
          entry = it->second.erase(entry);
        } else ++entry;
      }
      if (it->second.empty()) receivers_.erase(it);
    }
  }
  CancelPendingResumeQueries(handler, remote);
  const bool clear_all_sessions = (handler == nullptr && remote.empty());
  if (clear_all_sessions) {
    ClearReservedDirectories();
  } else {
    for (const auto& r : affected_remotes) {
      ClearControllerReceives(r);
      ClearReservedDirectories(r);
    }
  }
  {
    std::lock_guard conflict_lock(conflict_mutex_);
    if (clear_all_sessions) {
      pending_conflicts_.clear();
      active_conflict_existing_.clear();
      completed_conflicts_.clear();
    } else if (!affected_remotes.empty()) {
      std::erase_if(pending_conflicts_, [&](const PendingConflict& item) {
        return affected_remotes.count(item.remote_id) > 0;
      });
      std::erase_if(active_conflict_existing_, [&](const auto& entry) {
        return affected_remotes.count(entry.first.first) > 0;
      });
      std::erase_if(completed_conflicts_, [&](const auto& entry) {
        return affected_remotes.count(entry.first.first) > 0;
      });
    }
  }
  wake_.notify_all();
}

void FileTransferManager::ArchiveSession(const std::shared_ptr<RemoteSession>& session) {
  using Status = FileTransferState::FileTransferStatus;
  auto& state = session->file_transfer_;
  std::scoped_lock lock(state.file_transfer_list_mutex_, received_state_.file_transfer_list_mutex_);
  for (const auto& file : state.file_transfer_list_) {
    if (!file.parent_id) continue;
    auto& saved = archived_uploads_[file.file_id];
    saved = file;
    if (saved.status != Status::Completed && saved.status != Status::Cancelled) saved.status = Status::Failed;
    saved.rate_bps = 0;
  }
}

void FileTransferManager::PollReceivers() {
  std::vector<std::shared_ptr<FileReceiver>> receivers;
  {
    std::lock_guard lock(sessions_mutex_);
    for (const auto& [handler, peers] : receivers_)
      for (const auto& [remote, receiver] : peers) receivers.push_back(receiver.session);
  }
  for (const auto& receiver : receivers) receiver->Poll();
}

void FileTransferManager::Poll() {
  const auto now = std::chrono::steady_clock::now();
  std::lock_guard lock(received_state_.file_transfer_list_mutex_);
  for (auto& info : received_state_.file_transfer_list_) {
    const auto sample = receive_rate_samples_.find(info.file_id);
    if (sample == receive_rate_samples_.end()) continue;
    const auto elapsed = now - sample->second.updated;
    if (elapsed < std::chrono::seconds(1)) continue;
    const double seconds = std::chrono::duration<double>(elapsed).count();
    const auto bytes = info.sent_bytes >= sample->second.bytes
        ? info.sent_bytes - sample->second.bytes : 0;
    info.rate_bps = static_cast<uint32_t>((std::min)(bytes * 8.0 / seconds,
        static_cast<double>((std::numeric_limits<uint32_t>::max)())));
    sample->second = {now, info.sent_bytes};
  }
}

// Called with browser_mutex_ held, before the peer binding is removed or replaced.
void FileTransferManager::DisconnectBrowser(const std::string& remote) {
  browser_.Disconnect(remote);
  browser_opened_.erase(remote);
  browser_capabilities_.erase(remote);
  ClearControllerReceives(remote);
  ClearReservedDirectories(remote);
  std::lock_guard lock(received_state_.file_transfer_list_mutex_);
  for (auto& [_, task] : batches_) {
    if (task.remote_id != remote) continue;
    task.batch->disconnected = true;
    if (!task.batch->queued) {
      task.batch->queued = true;
      task.batch->error = "disconnected";
    }
  }
  std::erase_if(legacy_downloads_, [&](const auto& file) { return file.first == remote; });
  std::erase_if(reserved_rows_, [&](const auto& entry) {
    if (entry.first.first != remote) return false;
    auto& info = received_state_.file_transfer_list_[entry.second];
    if (info.status == FileTransferState::FileTransferStatus::Queued)
      info.status = FileTransferState::FileTransferStatus::Failed;
    return true;
  });
}

void FileTransferManager::SetBrowserSupport(PeerEventHandler* handler,
    const std::string& remote, bool supported, HostPlatform platform, bool drag_sources) {
  const auto props = owner_.FindRemoteSession(remote);
  const auto events = props ? props->peer_events_ : owner_.ControllerEvents(remote);
  if (!events || events.get() != handler || !events->DataAllowed()) return;
  std::lock_guard lock(browser_mutex_);
  if (const auto previous = browser_peers_.find(remote);
      previous != browser_peers_.end() && previous->second != events) {
    DisconnectBrowser(remote);
  }
  browser_peers_[remote] = events;
  browser_capabilities_[remote] = {supported, platform, drag_sources};
}

bool FileTransferManager::BrowserSupported(const std::string& remote) {
  std::lock_guard lock(browser_mutex_);
  const auto it = browser_capabilities_.find(remote);
  return it != browser_capabilities_.end() && it->second.supported;
}

bool FileTransferManager::SupportsDragSources(const std::string& remote) {
  std::lock_guard lock(browser_mutex_);
  const auto it = browser_capabilities_.find(remote);
  return it != browser_capabilities_.end() && it->second.drag_sources;
}

bool FileTransferManager::OpenBrowser(const std::string& remote) {
  auto props = owner_.FindRemoteSession(remote);
  auto events = props ? props->peer_events_ : owner_.ControllerEvents(remote);
  if (!events || !events->DataAllowed() || owner_.unattended_host_ ||
      (props ? props->view_only_ || props->closing_ ||
                   !props->connection_established_.load(std::memory_order_acquire)
             : !owner_.IsAuthorizedController(remote))) return false;
  std::lock_guard lock(browser_mutex_);
  if (const auto previous = browser_peers_.find(remote);
      previous != browser_peers_.end() && previous->second != events) {
    DisconnectBrowser(remote);
  }
  browser_peers_[remote] = events;
  // Opening the legacy file picker authorizes a send, not disk browsing.
  if (const auto it = browser_capabilities_.find(remote);
      it != browser_capabilities_.end() && it->second.supported) browser_opened_.insert(remote);
  return true;
}

void FileTransferManager::CloseBrowser(const std::string& remote) {
  std::lock_guard lock(browser_mutex_);
  browser_opened_.erase(remote);
}

std::string FileTransferManager::BeginBatch(const std::string& remote,
    const std::vector<std::string>& paths, bool download) {
  FileTransferState::FileTransferInfo task;
  task.remote_id = remote;
  task.receiving = download;
  task.file_id = file_transfer::Session::NextFileId();
  task.batch.emplace();
  if (!paths.empty()) {
    const auto& path = paths.front();
    const bool windows = path.starts_with("\\\\") || (path.size() > 1 && path[1] == ':');
    const auto slash = path.find_last_of(windows ? "/\\" : "/");
    task.file_name = path.substr(slash == std::string::npos ? 0 : slash + 1);
    if (paths.size() > 1) task.file_name += " +" + std::to_string(paths.size() - 1);
  }
  // Both peers can start their first copy simultaneously with the same local file ID.
  static const auto prefix = [] {
    std::random_device random;
    return std::to_string(random()) + "-" + std::to_string(random()) + "-";
  }();
  const auto key = prefix + std::to_string(task.file_id);
  std::lock_guard lock(received_state_.file_transfer_list_mutex_);
  batches_.emplace(key, std::move(task));
  return key;
}

bool FileTransferManager::Copy(const std::string& remote, const std::vector<std::string>& paths,
    const std::string& destination, bool download) {
  if (paths.empty()) return false;
  const auto key = BeginBatch(remote, paths, download);
  if (browser_.Copy(remote, paths, destination, download, key)) {
    if (!destination.empty() && destination != "@roots") {
      RememberBrowserDirectory(remote, !download, destination);
    }
    return true;
  }
  ObserveTransfer(remote, {{"transfer_id", key}, {"ok", false}, {"error", "busy"}});
  return false;
}

bool FileTransferManager::CopyToPoint(const std::string& remote, std::vector<std::string> paths,
    int x, int y, FileBrowser::DropError error) {
  if (paths.empty()) return false;
  const auto key = BeginBatch(remote, paths, false);
  if (browser_.CopyToPoint(remote, std::move(paths), x, y, std::move(error), key)) return true;
  ObserveTransfer(remote, {{"transfer_id", key}, {"ok", false}, {"error", "busy"}});
  return false;
}

bool FileTransferManager::DownloadDrop(const std::string& remote, std::vector<std::string> paths,
    FileBrowser::DropTarget target, FileBrowser::DropError error) {
  if (paths.empty() || !BrowserConnected(remote)) return false;
  const auto key = BeginBatch(remote, paths, true);
  if (browser_.DownloadDrop(remote, std::move(paths), std::move(target), key, std::move(error))) return true;
  ObserveTransfer(remote, {{"transfer_id", key}, {"ok", false}, {"error", "busy"}});
  return false;
}

void FileTransferManager::ObserveTransfer(const std::string& remote, const FileBrowser::Json& message) {
  const auto key = message.find("transfer_id");
  if (key == message.end() || !key->is_string()) return;
  std::lock_guard lock(received_state_.file_transfer_list_mutex_);
  auto batch = batches_.find(key->get_ref<const std::string&>());
  if (batch == batches_.end() || batch->second.remote_id != remote) return;
  auto& task = batch->second;
  auto& summary = *task.batch;
  if (summary.disconnected) return;
  const auto op = message.value("op", std::string{});
  if (op == "notice" && !task.receiving) return;
  if (op == "prepare" && task.receiving && !message.contains("file_count")) {
    // Older senders can echo the request ID without supplying a manifest. Show actual
    // receive rows once bytes arrive, and keep background notifications on the initiator.
    summary.legacy = true;
    for (const auto& item : message.at("items")) {
      if (const auto wire = item.at("file_id").get<uint32_t>()) legacy_downloads_.emplace(remote, wire);
    }
    return;
  }
  if (op == "legacy" || summary.legacy) {
    // Peers that do not echo operation IDs still report ordinary per-file progress.
    batches_.erase(batch);
    return;
  }
  if (op == "plan" || op == "prepare") {
    if ((op == "prepare") != task.receiving) return;
    if (message.contains("file_count") && message["file_count"].is_number_unsigned() &&
        message["file_count"] <= 4096 && message.contains("total_bytes") &&
        message["total_bytes"].is_number_unsigned()) {
      summary.scanned = true;
      summary.files = message["file_count"].get<size_t>();
      task.file_size = message["total_bytes"].get<uint64_t>();
    }
    if (op == "prepare") {
      auto& files = received_state_.file_transfer_list_;
      for (const auto& item : message.at("items")) {
        const auto wire = item.at("file_id").get<uint32_t>();
        if (!wire) continue;
        FileTransferState::FileTransferInfo info;
        info.receiving = true;
        info.notify_locally = false;
        info.remote_id = remote;
        info.parent_id = task.file_id;
        info.file_id = file_transfer::Session::NextFileId();
        info.wire_file_id = wire;
        if (const auto name = item.find("name"); name != item.end() && name->is_string())
          info.file_name = name->get<std::string>();
        if (const auto size = item.find("size"); size != item.end() && size->is_number_unsigned())
          info.file_size = size->get<uint64_t>();
        reserved_rows_[{remote, wire}] = files.size();
        files.push_back(std::move(info));
      }
    }
  } else if (op == "enqueue_failed" && !task.receiving) {
    const auto id = message.at("file_id").get<uint32_t>();
    auto& file = archived_uploads_[id];
    file.file_id = id;
    file.file_name = message.at("name").get<std::string>();
    file.file_size = message.at("size").get<uint64_t>();
    file.remote_id = remote;
    file.parent_id = task.file_id;
    file.status = FileTransferState::FileTransferStatus::Failed;
  } else if (!message.value("ok", true)) {
    summary.error = message.value("error", "unknown");
    summary.queued = true;
  } else if (message.value("message", "") == "queued") {
    summary.queued = true;
  }
}

std::vector<FileTransferManager::FileTransferState::FileTransferInfo>
FileTransferManager::TransferTasks(const std::string& remote) {
  using Status = FileTransferState::FileTransferStatus;
  auto files = BrowserTransfers(remote);
  std::set<uint32_t> present;
  for (const auto& file : files) if (file.parent_id && !file.receiving) present.insert(file.file_id);
  std::map<uint32_t, FileTransferState::FileTransferInfo> groups;
  {
    std::lock_guard lock(received_state_.file_transfer_list_mutex_);
    for (const auto& [id, file] : archived_uploads_)
      if ((remote.empty() || file.remote_id == remote) && !present.count(id)) files.push_back(file);
    for (const auto& [_, batch] : batches_)
      if (!batch.batch->legacy && (remote.empty() || batch.remote_id == remote))
        groups.emplace(batch.file_id, batch);
  }
  std::map<uint32_t, size_t> observed;
  for (const auto& file : files) {
    const auto found = groups.find(file.parent_id);
    if (found == groups.end()) continue;
    auto& group = found->second;
    auto& progress = *group.batch;
    ++observed[file.parent_id];
    if (!progress.scanned) group.file_size += file.file_size;
    group.sent_bytes += file.sent_bytes;
    group.rate_bps = static_cast<uint32_t>(std::min<uint64_t>(UINT32_MAX,
        uint64_t(group.rate_bps) + file.rate_bps));
    progress.completed += file.status == Status::Completed;
    progress.failed += file.status == Status::Failed;
    group.receiver_at_limit |= file.receiver_at_limit;
    progress.cancelled += file.status == Status::Cancelled;
  }
  for (auto& [id, group] : groups) {
    auto& progress = *group.batch;
    const auto count = observed[id];
    progress.files = std::max(progress.files, count);
    const auto finished = progress.completed + progress.failed + progress.cancelled;
    if (progress.disconnected && count < progress.files && progress.error.empty())
      progress.error = "disconnected";
    if (progress.queued && finished == count &&
        (finished == progress.files || !progress.error.empty())) {
      progress.failed += progress.files - count;
      group.status = !progress.error.empty() || progress.failed ? Status::Failed
          : progress.cancelled ? Status::Cancelled : Status::Completed;
    } else if (progress.scanned || count) group.status = group.receiving ? Status::Receiving : Status::Sending;
    files.push_back(std::move(group));
  }
  return files;
}

void FileTransferManager::CancelBrowserTransfer(const std::string& remote, uint32_t file_id) {
  for (const auto& info : BrowserTransfers(remote)) {
    if (info.file_id != file_id) continue;
    if (info.receiving) browser_.CancelTransfer(remote, info.wire_file_id);
    else CancelSend(file_id);
    return;
  }
}

bool FileTransferManager::BrowserConnected(const std::string& remote) {
  auto props = owner_.FindRemoteSession(remote);
  auto events = props ? props->peer_events_ : owner_.ControllerEvents(remote);
  if (!events || !events->DataAllowed() || owner_.unattended_host_ ||
      (props ? props->view_only_ || props->closing_ ||
                   !props->connection_established_.load(std::memory_order_acquire)
             : !owner_.IsAuthorizedController(remote))) return false;
  std::lock_guard lock(browser_mutex_);
  const auto it = browser_peers_.find(remote);
  return it != browser_peers_.end() && it->second == events;
}

bool FileTransferManager::SendBrowser(const std::string& remote, const FileBrowser::Json& message,
    PeerEventHandler* expected) {
  const auto data = message.dump(-1, ' ', false, FileBrowser::Json::error_handler_t::replace);
  return data.size() <= 60000 && SendBrowserFrame(remote, data.data(), data.size(),
      owner_.control_data_label_, expected);
}

bool FileTransferManager::SendBrowserFrame(const std::string& remote, const char* data, size_t size,
    const std::string& label, PeerEventHandler* expected) {
  if (!BrowserConnected(remote)) return false;
  auto props = owner_.FindRemoteSession(remote);
  std::shared_ptr<PeerEventHandler> events;
  { std::lock_guard lock(browser_mutex_); events = browser_peers_[remote]; }
  if (!events || (expected && expected != events.get())) return false;
  auto callback = events->EnterCallback();
  if (!callback || !events->DataAllowed()) return false;
  MiniRtcPeerPtr* peer = events->BoundPeer(props ? props->peer_ : owner_.peer_);
  if (!peer) return false;
  const auto wire_id = events->WireId(remote);
  return PeerSendReliableDataFrameToPeer(peer, data, size, label.c_str(), wire_id.data(), wire_id.size()) == 0;
}

void FileTransferManager::FinishRemoteFile(PeerEventHandler* handler, const std::string& remote,
    const FileBrowser::Json& message) {
  using Status = FileTransferState::FileTransferStatus;
  const auto key = message.find("transfer_id");
  const auto wire = message.find("file_id");
  const auto status = message.value("status", FileBrowser::Json{});
  if (key == message.end() || !key->is_string() || wire == message.end() ||
      !wire->is_number_unsigned() || *wire > UINT32_MAX || *wire == 0 ||
      (status != "failed" && status != "cancelled")) return;
  const auto id = wire->get<uint32_t>();
  size_t row;
  {
    std::lock_guard lock(received_state_.file_transfer_list_mutex_);
    const auto batch = batches_.find(key->get_ref<const std::string&>());
    if (batch == batches_.end() || !batch->second.receiving || batch->second.remote_id != remote) return;
    const auto& files = received_state_.file_transfer_list_;
    const auto file = std::find_if(files.rbegin(), files.rend(), [&](const auto& item) {
      return item.parent_id == batch->second.file_id && item.wire_file_id == id;
    });
    if (file == files.rend() || file->status == Status::Completed ||
        file->status == Status::Failed || file->status == Status::Cancelled) return;
    row = static_cast<size_t>(std::distance(files.begin(), file.base()) - 1);
  }
  // Cancelling the reserved receiver also removes any partially written file.
  // Its synchronous progress callback acquires the receive list lock.
  if (auto receiver = ReceiverFor(handler, remote, nullptr, nullptr, id)) receiver->CancelReceive(id);
  RevokeControllerReceive(remote, id);
  std::lock_guard lock(received_state_.file_transfer_list_mutex_);
  auto& file = received_state_.file_transfer_list_[row];
  if (file.status != Status::Completed) {
    file.status = status == "cancelled" ? Status::Cancelled : Status::Failed;
    file.rate_bps = 0;
  }
}

bool FileTransferManager::HandleBrowser(const char* data, size_t size,
    PeerEventHandler* handler, const std::string& remote) {
  constexpr size_t kMaxBrowserMessageBytes = 60000;
  if (!data || size > kMaxBrowserMessageBytes ||
      std::string_view(data, size).find("file_browser") == std::string_view::npos)
    return false;
  auto message = ParseBoundedJson(data, size, kMaxBrowserMessageBytes);
  if (!message.is_object() || message.value("type", FileBrowser::Json{}) != "file_browser") return false;
  auto props = owner_.FindRemoteSession(remote);
  auto events = props ? props->peer_events_ : owner_.ControllerEvents(remote);
  if (owner_.unattended_host_ || !events || events.get() != handler || !events->DataAllowed() ||
      (props ? props->view_only_ || props->closing_ ||
                   !props->connection_established_.load(std::memory_order_acquire)
             : !owner_.IsAuthorizedController(remote))) return true;
  bool opened;
  HostPlatform sender = HostPlatform::Unknown;
  {
    std::lock_guard lock(browser_mutex_);
    const auto previous = browser_peers_.find(remote);
    if (previous != browser_peers_.end() && previous->second != events) DisconnectBrowser(remote);
    browser_peers_[remote] = events;
    if (message.value("op", FileBrowser::Json{}) == "presentation") {
      // Older browser builds synchronized window visibility. Ignore that
      // optional event: progress now belongs exclusively to the local sender.
      return true;
    }
    opened = browser_opened_.count(remote);
    if (const auto it = browser_capabilities_.find(remote); it != browser_capabilities_.end())
      sender = it->second.platform;
  }
  // Strict role and direction isolation: a controlled host may NEVER browse,
  // read, or initiate arbitrary writes against a controller session, even when
  // the controller has opened the file manager window. Controller sessions only
  // accept replies, grant-authorized download prepares/notices, file_result,
  // and resume_reply corresponding to our own outbound resume_query.
  const auto op = message.value("op", FileBrowser::Json{});
  const bool controller_session = static_cast<bool>(props);
  if (controller_session && op != "reply" && op != "prepare" && op != "notice" &&
      op != "file_result" && op != "resume_reply") {
    if (message.contains("id")) SendBrowser(remote,
        {{"op", "reply"}, {"id", message["id"]}, {"type", "file_browser"},
         {"version", 1}, {"ok", false},
         {"error", opened ? "permission_denied" : "browser_not_open"}});
    return true;
  }
  if (op == "file_result") FinishRemoteFile(handler, remote, message);
  else if (!controller_session && op == "resume_query") {
    // Optional backward-compatible checkpoint probe (host side only; controller
    // sessions strictly refuse inbound probes under direction isolation).
    if (!message.contains("id") || !message["id"].is_string()) return true;
    const std::string& qid = message["id"].get_ref<const std::string&>();
    if (qid.empty() || qid.size() > 128) return true;
    const std::string q_name =
        (message.contains("file_name") && message["file_name"].is_string())
            ? message["file_name"].get<std::string>()
            : std::string{};
    const uint64_t q_size = message.contains("total_size") && message["total_size"].is_number_unsigned()
        ? message["total_size"].get<uint64_t>() : 0;
    const uint32_t q_file_id = message.contains("file_id") && message["file_id"].is_number_unsigned() &&
        message["file_id"].get<uint64_t>() <= UINT32_MAX
        ? message["file_id"].get<uint32_t>() : 0;
    if (!q_name.empty() && file_transfer::Session::IsSafeName(q_name) &&
        q_size > 0 && q_size <= file_transfer::kMaxReceiveFileSize) {
      std::filesystem::path target_dir = LookupReservedDirectory(remote, q_file_id);
      if (target_dir.empty()) {
        ReceiverFor(handler, remote, &target_dir, nullptr, 0, true);
      }
      if (!target_dir.empty()) {
        if (const auto cp = file_transfer::Session::FindResumeCheckpoint(target_dir, q_name, q_size)) {
          SendBrowser(remote, {{"type", "file_browser"}, {"version", 1}, {"op", "resume_reply"},
              {"id", qid}, {"ok", true}, {"resume_offset", cp->written_bytes},
              {"tail_sha256", cp->tail_sha256}}, handler);
          return true;
        }
      }
    }
    SendBrowser(remote, {{"type", "file_browser"}, {"version", 1}, {"op", "resume_reply"},
        {"id", qid}, {"ok", true}, {"resume_offset", 0}}, handler);
  } else if (op == "resume_reply") {
    if (message.contains("id") && message["id"].is_string()) {
      const std::string qid = message["id"].get<std::string>();
      if (qid.empty() || qid.size() > 128) return true;
      const bool ok =
          (message.contains("ok") && message["ok"].is_boolean())
              ? message["ok"].get<bool>()
              : false;
      const uint64_t offset = ok && message.contains("resume_offset") &&
          message["resume_offset"].is_number_unsigned()
          ? message["resume_offset"].get<uint64_t>() : 0;
      const std::string tail =
          (ok && message.contains("tail_sha256") && message["tail_sha256"].is_string())
              ? message["tail_sha256"].get<std::string>()
              : std::string{};
      CompleteResumeQuery(qid, remote, handler, offset, tail);
    }
    return true;
  } else if (op == "reply" && message.contains("id") && message["id"].is_string() &&
             message["id"].get_ref<const std::string&>().starts_with("rq-")) {
    CompleteResumeQuery(message["id"].get<std::string>(), remote, handler, 0, {});
    return true;
  } else browser_.Handle(remote, std::move(message), sender, controller_session);
  return true;
}

std::vector<FileTransferManager::FileTransferState::FileTransferInfo>
FileTransferManager::BrowserTransfers(const std::string& remote) {
  std::vector<FileTransferState::FileTransferInfo> result;
  const auto collect = [&](auto& state) {
    std::lock_guard lock(state.file_transfer_list_mutex_);
    for (const auto& info : state.file_transfer_list_)
      if (remote.empty() || info.remote_id == remote) result.push_back(info);
  };
  collect(global_state_); collect(received_state_);
  if (remote.empty()) {
    std::shared_lock lock(owner_.remote_sessions_mutex_);
    for (const auto& [_, props] : owner_.remote_sessions_) if (props) collect(props->file_transfer_);
  } else if (auto props = owner_.FindRemoteSession(remote)) collect(props->file_transfer_);
  return result;
}

}  // namespace crossdesk
