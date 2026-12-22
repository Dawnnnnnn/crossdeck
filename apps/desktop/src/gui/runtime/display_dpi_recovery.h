/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-22
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef CROSSDESK_GUI_RUNTIME_DISPLAY_DPI_RECOVERY_H_
#define CROSSDESK_GUI_RUNTIME_DISPLAY_DPI_RECOVERY_H_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

#include <nlohmann/json.hpp>

namespace crossdesk {

inline constexpr int kDisplayDpiRecoveryVersion = 1;
inline constexpr size_t kMaxDisplayDpiRecoveryEntries = 32;
inline constexpr size_t kMaxDisplayDpiKeyLength = 1024;
inline constexpr size_t kMaxDisplayDpiRecoveryFileBytes = 64 * 1024;
inline constexpr int32_t kMinDisplayDpiScaleRel = -11;
inline constexpr int32_t kMaxDisplayDpiScaleRel = 11;

inline bool IsValidDisplayDpiKey(const std::string& key) {
  return !key.empty() && key.size() <= kMaxDisplayDpiKeyLength &&
         key.find('\0') == std::string::npos;
}

inline bool IsValidDisplayDpiScaleRel(int32_t rel) {
  return rel >= kMinDisplayDpiScaleRel && rel <= kMaxDisplayDpiScaleRel;
}

struct DisplayDpiRecoveryRecord {
  int32_t original_rel = 0;
  int32_t applied_rel = 0;
  std::optional<int32_t> previous_rel;
  int original_percent = 0;
  int applied_percent = 0;
  bool is_virtual = false;

  bool Matches(int32_t current_rel) const {
    return current_rel == applied_rel ||
           (previous_rel.has_value() && current_rel == *previous_rel);
  }
};

struct DisplayDpiJournalStorage {
  std::function<bool(const std::filesystem::path&)> exists;
  std::function<std::string(const std::filesystem::path&)> read;
  std::function<void(const std::filesystem::path&, const std::string&)> write;
  std::function<bool(const std::filesystem::path&)> remove;
};

enum class DisplayDpiRecoverAction {
  kRestored = 0,
  kSkippedLocalChange = 1,
  kSkippedVirtualRemoved = 2,
  kRetryLater = 3,
};

struct DisplayDpiRecoverSummary {
  bool all_restored = true;
  int restored_count = 0;
  int skipped_local_change_count = 0;
  int skipped_virtual_removed_count = 0;
  int pending_count = 0;
};

// Crash-safe transactional journal for persistent system DPI modifications.
// Stored separately in display_dpi_recovery.json so display_mode_recovery.json
// stays strictly backward-compatible for rollbacks.
//
// Lifecycle: BeforeChange -> Prepare (Write Journal) -> Apply -> Verify -> Commit.
class DisplayDpiRecoveryJournal {
 public:
  bool Load(const std::filesystem::path& path, DisplayDpiJournalStorage storage,
            std::string* error = nullptr) {
    if (error) error->clear();
    path_ = path;
    storage_ = std::move(storage);
    records_.clear();
    dirty_ = false;
    corrupted_ = false;
    loaded_ = false;

    if (path_.empty() || !storage_.exists || !storage_.read ||
        !storage_.write || !storage_.remove) {
      if (error) *error = "invalid_journal_storage";
      return false;
    }

    loaded_ = true;
    try {
      if (!storage_.exists(path_)) {
        return true;
      }
      const std::string raw = storage_.read(path_);
      if (raw.size() > kMaxDisplayDpiRecoveryFileBytes) {
        throw std::runtime_error("display DPI recovery file too large");
      }
      const auto doc = nlohmann::json::parse(raw);
      if (!doc.is_object() || !doc.contains("version") ||
          !doc.contains("displays")) {
        throw std::runtime_error("missing required fields");
      }
      const auto& version = doc.at("version");
      if (!version.is_number_integer() || version.is_boolean() ||
          version.get<int>() != kDisplayDpiRecoveryVersion) {
        throw std::runtime_error("unsupported display DPI recovery version");
      }
      const auto& displays = doc.at("displays");
      if (!displays.is_object() ||
          displays.size() > kMaxDisplayDpiRecoveryEntries) {
        throw std::runtime_error("invalid display DPI recovery entries");
      }
      for (const auto& [key, item] : displays.items()) {
        if (!IsValidDisplayDpiKey(key) || !item.is_object()) {
          throw std::runtime_error("invalid display DPI recovery identity");
        }
        DisplayDpiRecoveryRecord record{};
        record.original_rel = ReadScaleRel(item.at("original_rel"));
        record.applied_rel = ReadScaleRel(item.at("applied_rel"));
        if (item.contains("previous_rel") && !item.at("previous_rel").is_null()) {
          record.previous_rel = ReadScaleRel(item.at("previous_rel"));
        }
        if (item.contains("original_percent")) {
          record.original_percent = ReadOptionalPercent(item.at("original_percent"));
        }
        if (item.contains("applied_percent")) {
          record.applied_percent = ReadOptionalPercent(item.at("applied_percent"));
        }
        if (item.contains("is_virtual")) {
          if (!item.at("is_virtual").is_boolean()) {
            throw std::runtime_error("invalid is_virtual flag");
          }
          record.is_virtual = item.at("is_virtual").get<bool>();
        }
        records_.emplace(key, std::move(record));
      }
      return true;
    } catch (const std::exception& ex) {
      // Preserve unreadable or newer-version journals on disk rather than
      // overwriting the only copy of the user's original DPI settings.
      records_.clear();
      corrupted_ = true;
      if (error) *error = ex.what();
      return false;
    }
  }

  bool Initialized() const { return loaded_ && !path_.empty(); }
  bool Healthy() const { return Initialized() && !corrupted_; }
  bool Corrupted() const { return corrupted_; }
  bool Empty() const { return records_.empty() && !dirty_; }
  size_t Size() const { return records_.size(); }
  const std::filesystem::path& Path() const { return path_; }

  const std::map<std::string, DisplayDpiRecoveryRecord>& Records() const {
    return records_;
  }

  std::optional<DisplayDpiRecoveryRecord> Find(
      const std::string& display_key) const {
    const auto it = records_.find(display_key);
    if (it == records_.end()) return std::nullopt;
    return it->second;
  }

  bool Prepare(const std::string& display_key, int32_t current_rel,
               int32_t target_rel, int current_percent, int target_percent,
               bool is_virtual, std::string* error = nullptr) {
    if (error) error->clear();
    if (!Healthy()) {
      if (error) {
        *error = corrupted_ ? "recovery_journal_corrupted"
                            : "recovery_journal_uninitialized";
      }
      return false;
    }
    if (!IsValidDisplayDpiKey(display_key) ||
        !IsValidDisplayDpiScaleRel(current_rel) ||
        !IsValidDisplayDpiScaleRel(target_rel)) {
      if (error) *error = "invalid_recovery_record";
      return false;
    }

    const bool was_dirty = dirty_;
    const auto it = records_.find(display_key);
    if (it == records_.end()) {
      if (records_.size() >= kMaxDisplayDpiRecoveryEntries) {
        if (error) *error = "recovery_journal_full";
        return false;
      }
      DisplayDpiRecoveryRecord record{};
      record.original_rel = current_rel;
      record.applied_rel = target_rel;
      record.original_percent = current_percent;
      record.applied_percent = target_percent;
      record.is_virtual = is_virtual;
      records_.emplace(display_key, record);
      if (Save(error)) return true;
      records_.erase(display_key);
      dirty_ = was_dirty;
      return false;
    }

    auto& saved = it->second;
    const DisplayDpiRecoveryRecord backup = saved;
    if (saved.Matches(current_rel)) {
      // Retain the original pre-session baseline across consecutive remote
      // changes. Record current_rel as previous_rel while apply is in flight.
      saved.previous_rel = current_rel;
      saved.applied_rel = target_rel;
      saved.applied_percent = target_percent;
      saved.is_virtual = is_virtual;
    } else {
      // Local user modified DPI between remote changes; adopt the user's new
      // setting as the baseline instead of restoring a superseded value.
      saved.original_rel = current_rel;
      saved.original_percent = current_percent;
      saved.previous_rel.reset();
      saved.applied_rel = target_rel;
      saved.applied_percent = target_percent;
      saved.is_virtual = is_virtual;
    }
    if (Save(error)) return true;
    saved = backup;
    dirty_ = was_dirty;
    return false;
  }

  bool Commit(const std::string& display_key, std::string* error = nullptr) {
    if (error) error->clear();
    if (!Healthy()) return false;
    const auto it = records_.find(display_key);
    if (it == records_.end()) return true;

    const bool was_dirty = dirty_;
    if (it->second.applied_rel == it->second.original_rel) {
      const DisplayDpiRecoveryRecord backup = it->second;
      records_.erase(it);
      if (Save(error)) return true;
      records_.emplace(display_key, backup);
      dirty_ = was_dirty;
      return false;
    }
    if (it->second.previous_rel.has_value()) {
      const auto backup_prev = it->second.previous_rel;
      it->second.previous_rel.reset();
      if (Save(error)) return true;
      it->second.previous_rel = backup_prev;
      dirty_ = was_dirty;
      return false;
    }
    return true;
  }

  bool RollbackPrepared(const std::string& display_key, int32_t active_rel,
                        int active_percent = 0, std::string* error = nullptr) {
    if (error) error->clear();
    if (!Healthy()) return false;
    const auto it = records_.find(display_key);
    if (it == records_.end()) return true;

    const bool was_dirty = dirty_;
    const DisplayDpiRecoveryRecord backup = it->second;
    if (active_rel == it->second.original_rel) {
      records_.erase(it);
      if (Save(error)) return true;
      records_.emplace(display_key, backup);
      dirty_ = was_dirty;
      return false;
    }
    if (it->second.previous_rel.has_value() &&
        active_rel == *it->second.previous_rel) {
      it->second.applied_rel = *it->second.previous_rel;
      if (active_percent > 0) it->second.applied_percent = active_percent;
      it->second.previous_rel.reset();
      if (Save(error)) return true;
      it->second = backup;
      dirty_ = was_dirty;
      return false;
    }
    // Unexpected active state after rollback failure: keep the record intact
    // so the next recovery attempt can inspect it safely.
    return false;
  }

  bool Forget(const std::string& display_key, std::string* error = nullptr) {
    if (error) error->clear();
    if (!Healthy()) return false;
    const auto it = records_.find(display_key);
    if (it == records_.end()) return true;
    const bool was_dirty = dirty_;
    const DisplayDpiRecoveryRecord backup = it->second;
    records_.erase(it);
    if (Save(error)) return true;
    records_.emplace(display_key, backup);
    dirty_ = was_dirty;
    return false;
  }

  template <typename RecoverFn>
  DisplayDpiRecoverSummary RecoverAll(RecoverFn&& recover_fn,
                                      std::string* error = nullptr) {
    if (error) error->clear();
    DisplayDpiRecoverSummary summary{};
    if (!Healthy()) {
      summary.all_restored = !corrupted_ && Empty();
      summary.pending_count = static_cast<int>(records_.size());
      if (corrupted_ && error) *error = "recovery_journal_corrupted";
      return summary;
    }
    if (Empty()) {
      summary.all_restored = true;
      return summary;
    }

    for (auto it = records_.begin(); it != records_.end();) {
      const DisplayDpiRecoverAction action = recover_fn(it->first, it->second);
      switch (action) {
        case DisplayDpiRecoverAction::kRestored:
          ++summary.restored_count;
          it = records_.erase(it);
          dirty_ = true;
          break;
        case DisplayDpiRecoverAction::kSkippedLocalChange:
          ++summary.skipped_local_change_count;
          it = records_.erase(it);
          dirty_ = true;
          break;
        case DisplayDpiRecoverAction::kSkippedVirtualRemoved:
          ++summary.skipped_virtual_removed_count;
          it = records_.erase(it);
          dirty_ = true;
          break;
        case DisplayDpiRecoverAction::kRetryLater:
        default:
          ++summary.pending_count;
          ++it;
          break;
      }
    }

    if (dirty_) {
      Save(error);
    }
    summary.all_restored = Empty();
    return summary;
  }

 private:
  static int32_t ReadScaleRel(const nlohmann::json& value) {
    if (!value.is_number_integer() || value.is_boolean()) {
      throw std::runtime_error("invalid scale_rel type");
    }
    const int64_t raw = value.get<int64_t>();
    if (raw < kMinDisplayDpiScaleRel || raw > kMaxDisplayDpiScaleRel) {
      throw std::runtime_error("scale_rel out of bounds");
    }
    return static_cast<int32_t>(raw);
  }

  static int ReadOptionalPercent(const nlohmann::json& value) {
    if (!value.is_number_integer() || value.is_boolean()) {
      throw std::runtime_error("invalid percent type");
    }
    const int64_t raw = value.get<int64_t>();
    if (raw < 0 || raw > 1000) {
      throw std::runtime_error("percent out of bounds");
    }
    return static_cast<int>(raw);
  }

  bool Save(std::string* error = nullptr) {
    dirty_ = true;
    try {
      if (records_.empty()) {
        if (storage_.exists(path_)) {
          if (!storage_.remove(path_)) {
            throw std::runtime_error("failed to remove empty display DPI recovery file");
          }
        }
      } else {
        auto displays = nlohmann::json::object();
        for (const auto& [key, record] : records_) {
          nlohmann::json item = {
              {"original_rel", record.original_rel},
              {"applied_rel", record.applied_rel},
              {"original_percent", record.original_percent},
              {"applied_percent", record.applied_percent},
              {"is_virtual", record.is_virtual},
          };
          if (record.previous_rel.has_value()) {
            item["previous_rel"] = *record.previous_rel;
          }
          displays[key] = std::move(item);
        }
        const std::string text =
            nlohmann::json{{"version", kDisplayDpiRecoveryVersion},
                           {"displays", std::move(displays)}}
                .dump();
        if (text.size() > kMaxDisplayDpiRecoveryFileBytes) {
          throw std::runtime_error("display DPI recovery file too large");
        }
        storage_.write(path_, text);
      }
      dirty_ = false;
      return true;
    } catch (const std::exception& ex) {
      if (error) *error = ex.what();
      return false;
    }
  }

  std::filesystem::path path_;
  DisplayDpiJournalStorage storage_;
  std::map<std::string, DisplayDpiRecoveryRecord> records_;
  bool loaded_ = false;
  bool corrupted_ = false;
  bool dirty_ = false;
};

}  // namespace crossdesk

#endif  // CROSSDESK_GUI_RUNTIME_DISPLAY_DPI_RECOVERY_H_
