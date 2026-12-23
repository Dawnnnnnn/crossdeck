#include "windows_unlock_credentials.h"

#include <algorithm>
#include <mutex>
#include <string_view>
#include <unordered_map>

namespace crossdesk::unlock {
namespace {
constexpr auto purpose = credential_store::Purpose::ScreenUnlock;
std::mutex vault_mutex;
uint64_t revision = 0;
std::unordered_map<std::string, uint64_t> revisions;

// Only history records carry metadata. A real password can contain any of these strings.
constexpr std::string_view kBlank = "blank:";
constexpr std::string_view kBlankDraft = "blank:pending";
constexpr std::string_view kPin = "pin:";
constexpr std::string_view kPinDraft = "!pin:";
constexpr std::string_view kPinTargetSuffix = ":pin";
constexpr std::string_view kWindows = "CrossDeck/WindowsUnlock/viewer/";
constexpr std::string_view kLinux = "CrossDeck/LinuxUnlock/viewer/";
constexpr std::string_view kMacos = "CrossDeck/MacUnlock/viewer/";
bool IsAccount(std::string_view entry) {
  std::string_view prefix = kWindows;
  if (entry.rfind(kLinux, 0) == 0) {
    prefix = kLinux;
  } else if (entry.rfind(kMacos, 0) == 0) {
    prefix = kMacos;
  }
  return entry.size() == prefix.size() + 64 && entry.compare(0, prefix.size(), prefix) == 0 &&
         entry.find_first_not_of("0123456789abcdef", prefix.size()) == std::string::npos;
}

bool WindowsAccount(std::string_view target) {
  return target.rfind(kWindows, 0) == 0 && IsAccount(target);
}

std::string PinTarget(const std::string& target) {
  std::string out = target;
  out.append(kPinTargetSuffix.data(), kPinTargetSuffix.size());
  return out;
}

bool BlankLink(std::string_view entry) {
  return entry.rfind(kBlank, 0) == 0 && WindowsAccount(entry.substr(kBlank.size()));
}

bool PinLink(std::string_view entry) {
  return entry.rfind(kPin, 0) == 0 && WindowsAccount(entry.substr(kPin.size()));
}

bool PinDraft(std::string_view entry) {
  return entry.rfind(kPinDraft, 0) == 0 && entry.size() > kPinDraft.size();
}

std::string_view StripLinkPrefix(std::string_view entry, bool* was_blank = nullptr,
                                 bool* was_pin = nullptr) {
  if (was_blank) *was_blank = false;
  if (was_pin) *was_pin = false;
  if (BlankLink(entry)) {
    if (was_blank) *was_blank = true;
    return entry.substr(kBlank.size());
  }
  if (PinLink(entry)) {
    if (was_pin) *was_pin = true;
    return entry.substr(kPin.size());
  }
  return entry;
}

void ClearPasswordSecret(Password& pw) {
  if (!pw.text.empty()) {
    OPENSSL_cleanse(pw.text.data(), pw.text.size());
    pw.text.clear();
  }
  pw.blank = false;
  pw.mode = kPasswordMode;
}

bool LinkAccount(const std::string& history, const std::string& target, bool blank = false,
                 bool pin = false) {
  Secret link;
  if (pin) {
    link.text.assign(kPin.data(), kPin.size());
  } else if (blank) {
    link.text.assign(kBlank.data(), kBlank.size());
  }
  link.text += target;
  if (!credential_store::Save(purpose, history, link)) return false;
  revisions[history] = ++revision;
  return true;
}
}  // namespace

bool VaultAvailable() { return credential_store::Available(purpose); }

std::shared_ptr<SavedPassword> LookupPassword(const std::string& history, const std::string& target,
                                              bool allow_blank, bool allow_pin) {
  std::lock_guard lock(vault_mutex);
  auto result = std::make_shared<SavedPassword>();
  result->history = history;
  result->target = target;
  Secret entry;
  credential_store::Load(purpose, history, entry);
  // An offline edit before the first signed account offer is a draft. Only an
  // explicit submission in the control window may send it to this account.
  const bool is_windows = WindowsAccount(target);
  const bool can_use_blank = allow_blank && is_windows;
  const bool can_use_pin = allow_pin && is_windows;
  if (entry.text == kBlankDraft && can_use_blank) {
    result->password.blank = true;
    result->password.mode = kPasswordMode;
    result->confirm = true;
  } else if (PinDraft(entry.text) && can_use_pin) {
    result->password.text.assign(entry.text, kPinDraft.size());
    result->password.blank = false;
    result->password.mode = kPinMode;
    if (result->password.Valid()) {
      result->confirm = true;
    } else {
      ClearPasswordSecret(result->password);
    }
  } else if (BlankLink(entry.text) &&
             entry.text.compare(kBlank.size(), std::string::npos, target) == 0) {
    result->password.blank = can_use_blank;
    result->password.mode = kPasswordMode;
  } else if (PinLink(entry.text) &&
             entry.text.compare(kPin.size(), std::string::npos, target) == 0) {
    if (can_use_pin && credential_store::Load(purpose, PinTarget(target), result->password)) {
      result->password.blank = false;
      result->password.mode = kPinMode;
      if (!result->password.Valid()) {
        ClearPasswordSecret(result->password);
      }
    } else if (!can_use_pin && credential_store::Load(purpose, target, result->password)) {
      result->password.blank = false;
      result->password.mode = kPasswordMode;
    }
  } else if (!entry.text.empty() && entry.text.front() == '?') {
    result->password.text.assign(entry.text, 1);
    result->password.mode = kPasswordMode;
    result->confirm = !result->password.text.empty();
  } else {
    // Only a previously remembered account may become the offline edit target.
    // A different signed offer alone does not change that association.
    if (credential_store::Load(purpose, target, result->password)) {
      result->password.mode = kPasswordMode;
      if (entry.text != target) LinkAccount(history, target);
    } else if (can_use_pin &&
               credential_store::Load(purpose, PinTarget(target), result->password)) {
      result->password.blank = false;
      result->password.mode = kPinMode;
      if (result->password.Valid()) {
        std::string expected_link(kPin.data(), kPin.size());
        expected_link += target;
        if (entry.text != expected_link) LinkAccount(history, target, false, true);
      } else {
        ClearPasswordSecret(result->password);
      }
    }
  }
  result->revision = (std::max)(revisions[history], revisions[target]);
  return result;
}

std::shared_ptr<SavedPassword> LookupPasswordForMode(const std::string& history,
                                                     const std::string& target, bool allow_blank,
                                                     std::string_view mode) {
  std::lock_guard lock(vault_mutex);
  auto result = std::make_shared<SavedPassword>();
  result->history = history;
  result->target = target;
  const bool want_pin = (NormalizeMode(mode) == kPinMode);
  const bool is_windows = WindowsAccount(target);
  Secret entry;
  credential_store::Load(purpose, history, entry);

  if (want_pin) {
    if (is_windows) {
      if (PinDraft(entry.text)) {
        result->password.text.assign(entry.text, kPinDraft.size());
        result->password.blank = false;
        result->password.mode = kPinMode;
        if (result->password.Valid()) {
          result->confirm = true;
        } else {
          ClearPasswordSecret(result->password);
        }
      } else if (credential_store::Load(purpose, PinTarget(target), result->password)) {
        result->password.blank = false;
        result->password.mode = kPinMode;
        if (!result->password.Valid()) {
          ClearPasswordSecret(result->password);
        }
      }
    }
    result->revision = (std::max)(revisions[history], revisions[target]);
    return result;
  }

  const bool can_use_blank = allow_blank && is_windows;
  if (entry.text == kBlankDraft && can_use_blank) {
    result->password.blank = true;
    result->password.mode = kPasswordMode;
    result->confirm = true;
  } else if (BlankLink(entry.text) &&
             entry.text.compare(kBlank.size(), std::string::npos, target) == 0) {
    result->password.blank = can_use_blank;
    result->password.mode = kPasswordMode;
  } else if (!entry.text.empty() && entry.text.front() == '?') {
    result->password.text.assign(entry.text, 1);
    result->password.mode = kPasswordMode;
    result->confirm = !result->password.text.empty();
  } else if (credential_store::Load(purpose, target, result->password)) {
    result->password.blank = false;
    result->password.mode = kPasswordMode;
  }
  result->revision = (std::max)(revisions[history], revisions[target]);
  return result;
}

bool EditPassword(const std::string& history, const Password& value) {
  if (!value.Valid()) return false;
  std::lock_guard lock(vault_mutex);
  Secret entry;
  bool missing = false;
  if (!credential_store::Load(purpose, history, entry, &missing) && !missing) return false;
  bool was_blank = false;
  bool was_pin = false;
  const std::string account(StripLinkPrefix(entry.text, &was_blank, &was_pin));
  if (value.IsPin()) {
    if (IsAccount(account) && !WindowsAccount(account)) return false;
    if (WindowsAccount(account)) {
      if (!credential_store::Save(purpose, PinTarget(account), value)) return false;
      if (!LinkAccount(history, account, /*blank=*/false, /*pin=*/true)) return false;
      revisions[account] = ++revision;
    } else {
      Secret draft;
      draft.text.assign(kPinDraft.data(), kPinDraft.size());
      draft.text += value.text;
      if (!credential_store::Save(purpose, history, draft)) return false;
    }
    revisions[history] = ++revision;
    return true;
  }
  if (value.blank) {
    // Even an already linked account must confirm the change once before automatic use.
    if (IsAccount(account) && !WindowsAccount(account)) return false;
    Secret draft;
    draft.text = kBlankDraft;
    if (!credential_store::Save(purpose, history, draft)) return false;
    if (IsAccount(account) && !was_blank && !was_pin) {
      revisions[account] = ++revision;
      if (!credential_store::Remove(purpose, account)) {
        LinkAccount(history, account);
        return false;
      }
    }
  } else if (IsAccount(account)) {
    if ((was_blank || was_pin) && !LinkAccount(history, account)) return false;
    if (!credential_store::Save(purpose, account, value)) return false;
    revisions[account] = ++revision;
  } else {
    Secret draft;
    draft.text = "?";
    draft.text += value.text;
    if (!credential_store::Save(purpose, history, draft)) return false;
  }
  revisions[history] = ++revision;
  return true;
}

bool IsCurrent(const SavedPassword& saved) {
  std::lock_guard lock(vault_mutex);
  return saved.revision == (std::max)(revisions[saved.history], revisions[saved.target]);
}

bool FinishPassword(const SavedPassword& saved, bool accepted, const Password* remember) {
  std::lock_guard lock(vault_mutex);
  if (saved.revision != (std::max)(revisions[saved.history], revisions[saved.target])) return true;
  if (accepted && remember) {
    if (!remember->Valid()) return false;
    if (remember->IsPin()) {
      if (!WindowsAccount(saved.target) ||
          !credential_store::Save(purpose, PinTarget(saved.target), *remember)) {
        return false;
      }
      revisions[saved.target] = ++revision;
      return LinkAccount(saved.history, saved.target, /*blank=*/false, /*pin=*/true);
    }
    if (remember->blank) {
      if (!WindowsAccount(saved.target) || !credential_store::Remove(purpose, saved.target)) {
        return false;
      }
    } else if (!credential_store::Save(purpose, saved.target, *remember)) {
      return false;
    }
    revisions[saved.target] = ++revision;
    return LinkAccount(saved.history, saved.target, remember->blank, /*pin=*/false);
  }
  if (!accepted && !saved.confirm && saved.password.blank) {
    return LinkAccount(saved.history, saved.target);
  }
  if ((accepted && saved.confirm) || (!accepted && !saved.confirm && saved.password.HasValue())) {
    if (saved.password.IsPin()) {
      if (!WindowsAccount(saved.target) ||
          !credential_store::Remove(purpose, PinTarget(saved.target))) {
        return false;
      }
    } else if (!credential_store::Remove(purpose, saved.target)) {
      return false;
    }
    revisions[saved.target] = ++revision;
    if (accepted) {
      return LinkAccount(saved.history, saved.target, /*blank=*/false, /*pin=*/false);
    }
    return true;
  }
  return true;
}

bool ForgetPassword(const std::string& history) {
  std::lock_guard lock(vault_mutex);
  revisions[history] = ++revision;
  Secret entry;
  bool missing = false;
  if (!credential_store::Load(purpose, history, entry, &missing) && !missing) return false;
  const std::string account(StripLinkPrefix(entry.text));
  if (IsAccount(account)) {
    revisions[account] = ++revision;
    if (!credential_store::Remove(purpose, account)) return false;
    if (WindowsAccount(account) && !credential_store::Remove(purpose, PinTarget(account))) {
      return false;
    }
  }
  return credential_store::Remove(purpose, history);
}

bool ForgetPassword(const std::string& history, std::string_view mode) {
  std::lock_guard lock(vault_mutex);
  revisions[history] = ++revision;
  Secret entry;
  bool missing = false;
  if (!credential_store::Load(purpose, history, entry, &missing) && !missing) return false;
  if (missing) return true;
  const bool want_pin = (NormalizeMode(mode) == kPinMode);
  bool was_blank = false;
  bool was_pin = false;
  const std::string account(StripLinkPrefix(entry.text, &was_blank, &was_pin));

  if (want_pin) {
    if (PinDraft(entry.text)) {
      return credential_store::Remove(purpose, history);
    }
    if (WindowsAccount(account)) {
      revisions[account] = ++revision;
      if (!credential_store::Remove(purpose, PinTarget(account))) return false;
      if (was_pin) {
        Secret existing_password;
        bool pw_missing = false;
        if (credential_store::Load(purpose, account, existing_password, &pw_missing)) {
          return LinkAccount(history, account, /*blank=*/false, /*pin=*/false);
        }
        return credential_store::Remove(purpose, history);
      }
    }
    return true;
  }

  if (entry.text == kBlankDraft || (!entry.text.empty() && entry.text.front() == '?')) {
    return credential_store::Remove(purpose, history);
  }
  if (IsAccount(account)) {
    revisions[account] = ++revision;
    if (!credential_store::Remove(purpose, account)) return false;
    if (!was_pin) {
      if (WindowsAccount(account)) {
        Secret existing_pin;
        bool pin_missing = false;
        if (credential_store::Load(purpose, PinTarget(account), existing_pin, &pin_missing)) {
          return LinkAccount(history, account, /*blank=*/false, /*pin=*/true);
        }
      }
      return credential_store::Remove(purpose, history);
    }
  }
  return true;
}
}  // namespace crossdesk::unlock
