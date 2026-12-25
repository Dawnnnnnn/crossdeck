#ifndef CROSSDESK_GUI_FILE_TRANSFER_MANAGER_H_
#define CROSSDESK_GUI_FILE_TRANSFER_MANAGER_H_

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "file_transfer.h"
#include <file_browser.h>
#include "features/file_transfer/file_browser_directory_store.h"
#include "runtime/remote_session.h"

namespace crossdesk {

class GuiRuntime;
class PeerEventHandler;

class FileTransferManager {
 public:
  using FileTransferState = gui_detail::FileTransferState;
  using RemoteSession = gui_detail::RemoteSession;
  explicit FileTransferManager(GuiRuntime& owner);
  ~FileTransferManager();
  FileTransferState& global_state();
  FileTransferState& received_state();
  FileTransferState& state_for(const std::shared_ptr<RemoteSession>& props);
  // A reserved ID keeps a DeskHub notification stable while waiting for a slot.
  bool ProcessSelectedFile(const std::string& path, const std::shared_ptr<RemoteSession>& props,
                           const std::string& file_label, const std::string& remote_id = "",
                           uint32_t file_id = 0, const std::string& transfer_id = {},
                           bool requested_by_peer = false);
  void HandleAck(const char* data, size_t size, PeerEventHandler* handler, const std::string& remote);
  void Receive(const char* data, size_t size, PeerEventHandler* handler, const std::string& remote);
  void Connected(PeerEventHandler* handler, const std::string& remote);
  void Cancel(PeerEventHandler* handler, const std::string& remote = "");
  bool CancelSend(uint32_t file_id);
  void ArchiveSession(const std::shared_ptr<RemoteSession>& session);
  void Poll();
  void Shutdown();
  FileBrowser& browser() { return browser_; }
  bool OpenBrowser(const std::string& remote);
  void CloseBrowser(const std::string& remote);
  void SetBrowserSupport(PeerEventHandler* handler, const std::string& remote, bool supported,
                         HostPlatform platform, bool drag_sources);
  bool SupportsDragSources(const std::string& remote);
  bool BrowserSupported(const std::string& remote);
  bool BrowserConnected(const std::string& remote);
  bool HandleBrowser(const char* data, size_t size, PeerEventHandler* handler,
                     const std::string& remote);
  std::vector<FileTransferState::FileTransferInfo> BrowserTransfers(const std::string& remote);
  bool Copy(const std::string& remote, const std::vector<std::string>& paths,
            const std::string& destination, bool download);
  bool DownloadDrop(const std::string& remote, std::vector<std::string> paths,
                    FileBrowser::DropTarget target, FileBrowser::DropError error);
  bool CopyToPoint(const std::string& remote, std::vector<std::string> paths,
                   int x, int y, FileBrowser::DropError error);
  std::vector<FileTransferState::FileTransferInfo> TransferTasks(const std::string& remote = {});
  void CancelBrowserTransfer(const std::string& remote, uint32_t file_id);
  static constexpr size_t kMaxConcurrentSendsPerSession = 3;
  struct PendingConflict {
    std::string remote_id;
    uint32_t wire_file_id = 0;
    std::string file_name;
    std::filesystem::path target_directory;
    std::filesystem::path existing_path;
  };
  void SetConflictPolicy(file_transfer::ConflictPolicy policy);
  file_transfer::ConflictPolicy GetConflictPolicy() const;
  std::optional<PendingConflict> NextPendingConflict(const std::string& remote = {});
  bool ResolveFileConflict(const std::string& remote, uint32_t wire_file_id,
                           file_transfer::ConflictPolicy choice,
                           bool remember_as_default = false);
  size_t ActiveSendCount(const std::shared_ptr<RemoteSession>& props);
  std::string ResolveInitialLocalDirectory(const std::string& remote);
  std::string ResolveInitialRemoteDirectory(const std::string& remote);
  void RememberBrowserDirectory(const std::string& remote, bool is_remote, const std::string& path);
  void ClearRememberedBrowserDirectory(const std::string& remote, bool is_remote);
  std::string ResolveLastLocalDirectory();

 private:
  void EnsureDirectoryStoreLoaded();
  std::string BrowserDeviceKey(const std::string& remote) const;
  std::filesystem::path ResolveReceiveDirectory(const std::filesystem::path& default_directory);
  bool ReserveFile(const std::string& remote, uint32_t id, const std::filesystem::path& directory,
                   const std::string& name);
  void DisconnectBrowser(const std::string& remote);
  void FinishRemoteFile(PeerEventHandler* handler, const std::string& remote, const FileBrowser::Json& message);
  std::string BeginBatch(const std::string& remote, const std::vector<std::string>& paths, bool download);
  void ObserveTransfer(const std::string& remote, const FileBrowser::Json& message);
  struct Sender {
    std::shared_ptr<file_transfer::Session> session;
    std::shared_ptr<PeerEventHandler> handler;
    std::string remote;
  };
  struct Receiver {
    std::shared_ptr<FileReceiver> session;
    std::shared_ptr<PeerEventHandler> handler;
    std::filesystem::path default_directory;
  };
  void ProcessQueue(std::shared_ptr<RemoteSession> props);
  std::shared_ptr<FileReceiver> ReceiverFor(PeerEventHandler* handler, const std::string& remote,
                                            std::filesystem::path* directory = nullptr,
                                            std::shared_ptr<PeerEventHandler>* out_events = nullptr,
                                            uint32_t file_id = 0,
                                            bool for_reservation = false);
  bool IsControllerReceiveAuthorized(const std::string& remote, uint32_t file_id);
  void AuthorizeControllerReceive(const std::string& remote, uint32_t file_id);
  void RevokeControllerReceive(const std::string& remote, uint32_t file_id);
  void ClearControllerReceives(const std::string& remote = {});
  bool SendBrowser(const std::string& remote, const FileBrowser::Json& message,
                   PeerEventHandler* expected = nullptr);
  bool SendBrowserFrame(const std::string& remote, const char* data, size_t size,
                        const std::string& label, PeerEventHandler* expected = nullptr);
  void UpdateProgress(FileTransferState& state,
                      const file_transfer::SendState& progress,
                      std::chrono::steady_clock::time_point now,
                      uint64_t& last_bytes,
                      std::chrono::steady_clock::time_point& last_update,
                      uint32_t& last_rate_bps);
  void UpdateReceiveProgress(const file_transfer::ReceiveState& progress,
                             std::unordered_map<uint32_t, size_t>& notifications,
                             const std::string& remote_id);
  struct ReceiveRateSample {
    std::chrono::steady_clock::time_point updated;
    uint64_t bytes = 0;
  };
  std::mutex workers_mutex_, sessions_mutex_, wake_mutex_;
  std::condition_variable wake_;
  std::vector<std::future<void>> workers_;
  // Guarded by workers_mutex_. Allows up to kMaxConcurrentSendsPerSession concurrent
  // streams per FileTransferState instead of a single serial slot.
  std::unordered_map<const FileTransferState*, size_t> active_sends_by_state_;
  std::atomic<bool> stopping_{false};
  std::unordered_map<uint32_t, Sender> senders_;
  std::unordered_map<PeerEventHandler*, std::unordered_map<std::string, Receiver>> receivers_;
  std::unordered_map<PeerEventHandler*, std::set<std::string>> disconnected_;
  GuiRuntime& owner_;
  FileTransferState global_state_;
  // Keep received files separate from outgoing queues.
  FileTransferState received_state_;
  // Guarded by received_state_.file_transfer_list_mutex_.
  std::unordered_map<uint32_t, ReceiveRateSample> receive_rate_samples_;
  // The batch headers and incoming reservations share the receive list lock.
  std::map<std::string, FileTransferState::FileTransferInfo> batches_;
  std::map<uint32_t, FileTransferState::FileTransferInfo> archived_uploads_;
  std::map<std::pair<std::string, uint32_t>, size_t> reserved_rows_;
  std::set<std::pair<std::string, uint32_t>> legacy_downloads_;
  std::mutex browser_mutex_;
  std::map<std::string, std::shared_ptr<PeerEventHandler>> browser_peers_;
  std::set<std::string> browser_opened_;
  // Leaf lock: never acquire another mutex while holding this lock.
  std::mutex authorized_receives_mutex_;
  std::set<std::pair<std::string, uint32_t>> authorized_controller_receives_;
  struct BrowserCapabilities { bool supported; HostPlatform platform; bool drag_sources; };
  std::map<std::string, BrowserCapabilities> browser_capabilities_;
  FileBrowser browser_;
  std::mutex directory_store_init_mutex_;
  bool directory_store_loaded_ = false;
  FileBrowserDirectoryStore directory_store_;
  struct SavePathValidationCache {
    std::string configured;
    std::filesystem::path resolved;
    bool valid = false;
    std::chrono::steady_clock::time_point checked_at{};
    std::chrono::steady_clock::time_point last_warn_at{};
  };
  std::mutex save_path_cache_mutex_;
  SavePathValidationCache save_path_cache_;

  using ConflictKey = std::pair<std::string, uint32_t>;
  struct ActiveConflictRecord {
    std::filesystem::path existing_path;
    uint64_t session_id = 0;
  };
  struct CompletedConflictRecord {
    std::filesystem::path published_path;
    std::filesystem::path existing_path;
  };
  std::mutex conflict_mutex_;
  std::deque<PendingConflict> pending_conflicts_;
  std::map<ConflictKey, ActiveConflictRecord> active_conflict_existing_;
  std::map<ConflictKey, CompletedConflictRecord> completed_conflicts_;

  struct ResumeProbeResult {
    uint64_t resume_offset = 0;
    std::string tail_sha256;
  };
  struct PendingResumeQuery {
    std::string remote;
    PeerEventHandler* handler = nullptr;
    std::mutex mutex;
    std::condition_variable cv;
    bool done = false;
    ResumeProbeResult result;
  };
  ResumeProbeResult QueryResumeCheckpoint(const std::string& remote,
                                          PeerEventHandler* handler,
                                          uint32_t file_id,
                                          const std::string& file_name,
                                          uint64_t file_size);
  void CompleteResumeQuery(const std::string& query_id,
                           const std::string& remote,
                           PeerEventHandler* handler,
                           uint64_t resume_offset,
                           std::string tail_sha256);
  void CancelPendingResumeQueries(PeerEventHandler* handler = nullptr,
                                  const std::string& remote = {});
  std::filesystem::path LookupReservedDirectory(const std::string& remote,
                                                uint32_t file_id);
  void ClearReservedDirectory(const std::string& remote, uint32_t file_id);
  void ClearReservedDirectories(const std::string& remote = {});
  std::mutex reserved_dirs_mutex_;
  std::map<ConflictKey, std::filesystem::path> reserved_directories_;
  std::mutex resume_queries_mutex_;
  std::atomic<uint64_t> next_resume_query_id_{1};
  std::unordered_map<std::string, std::shared_ptr<PendingResumeQuery>> pending_resume_queries_;

  struct IncomingChunk {
    std::shared_ptr<FileReceiver> receiver;
    std::shared_ptr<PeerEventHandler> events;
    std::string remote;
    std::filesystem::path directory;
    std::vector<char> bytes;
  };
  void WriteIncoming();
  void PollReceivers();
  std::mutex incoming_mutex_;
  std::condition_variable incoming_ready_;
  std::deque<IncomingChunk> incoming_;
  size_t incoming_bytes_ = 0;
  std::thread writer_;
};

}  // namespace crossdesk

#endif
