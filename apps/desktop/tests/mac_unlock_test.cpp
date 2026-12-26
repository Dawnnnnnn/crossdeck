#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <openssl/hpke.h>

#include "credential_store.h"
#include "platform/macos/gui/runtime/mac_unlock.h"
#include "runtime/unlock_exchange.h"
#include "windows_unlock_credentials.h"

namespace crossdesk::credential_store {
namespace {
std::map<std::string, std::string> g_mock_vault;
bool g_mock_available = true;
}  // namespace

bool Available(Purpose) { return g_mock_available; }

bool Load(Purpose, const std::string& target, Secret& result, bool* missing) {
  if (missing) *missing = false;
  if (!g_mock_available) return false;
  const auto it = g_mock_vault.find(target);
  if (it == g_mock_vault.end()) {
    if (missing) *missing = true;
    return false;
  }
  result.text = it->second;
  return true;
}

bool Save(Purpose, const std::string& target, const Secret& value) {
  if (!g_mock_available || value.text.empty()) return false;
  g_mock_vault[target] = value.text;
  return true;
}

bool Remove(Purpose, const std::string& target) {
  if (!g_mock_available) return false;
  g_mock_vault.erase(target);
  return true;
}

}  // namespace crossdesk::credential_store

namespace {

bool Expect(bool condition, const char* message) {
  if (condition) return true;
  std::cerr << "FAIL: " << message << '\n';
  return false;
}

bool IsLowerHex(const std::string& value, size_t expected_len) {
  return value.size() == expected_len &&
         value.find_first_not_of("0123456789abcdef") == std::string::npos;
}

nlohmann::json ForgeSingleNulCiphertext(const crossdesk::unlock::Offer& offer,
                                        const std::string& route) {
  constexpr OSSL_HPKE_SUITE suite{OSSL_HPKE_KEM_ID_X25519, OSSL_HPKE_KDF_ID_HKDF_SHA256,
                                  OSSL_HPKE_AEAD_ID_AES_GCM_128};
  std::vector<unsigned char> pub(32);
  for (size_t i = 0; i < 32; ++i) {
    auto hex_nibble = [](char c) -> unsigned char {
      return static_cast<unsigned char>(c >= 'a' ? (c - 'a' + 10) : (c - '0'));
    };
    pub[i] = static_cast<unsigned char>((hex_nibble(offer.recipient[2 * i]) << 4) |
                                        hex_nibble(offer.recipient[2 * i + 1]));
  }
  auto info = offer.Transcript(route);
  OSSL_HPKE_CTX* ctx =
      OSSL_HPKE_CTX_new(OSSL_HPKE_MODE_BASE, suite, OSSL_HPKE_ROLE_SENDER, nullptr, nullptr);
  std::array<unsigned char, 32> enc{};
  size_t enc_len = enc.size();
  const unsigned char nul[1] = {0};
  size_t ct_len = OSSL_HPKE_get_ciphertext_size(suite, sizeof(nul));
  std::vector<unsigned char> ct(ct_len);
  const bool ok =
      ctx &&
      OSSL_HPKE_encap(ctx, enc.data(), &enc_len, pub.data(), pub.size(),
                      reinterpret_cast<const unsigned char*>(info.data()), info.size()) == 1 &&
      OSSL_HPKE_seal(ctx, ct.data(), &ct_len, nullptr, 0, nul, sizeof(nul)) == 1;
  OSSL_HPKE_CTX_free(ctx);
  if (!ok) throw std::runtime_error("Failed to forge test ciphertext");

  auto to_hex = [](const unsigned char* data, size_t size) {
    constexpr char digits[] = "0123456789abcdef";
    std::string out(size * 2, '0');
    for (size_t i = 0; i < size; ++i) {
      out[2 * i] = digits[data[i] >> 4];
      out[2 * i + 1] = digits[data[i] & 15];
    }
    return out;
  };
  return {{"enc", to_hex(enc.data(), enc_len)}, {"ciphertext", to_hex(ct.data(), ct_len)}};
}

bool TestMacosOfferValidationAndDomains() {
  using crossdesk::unlock::Offer;
  bool ok = true;

  Offer mac{"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
            "host-ed25519-pub", std::string(64, 'a'), "macos:501:alice", false};
  ok &= Expect(mac.IsMacos() && !mac.IsLinux(), "macos offer detection");
  ok &= Expect(std::string(mac.MessageType()) == crossdesk::unlock::kMacosType,
               "macos message type must be kMacosType");
  ok &= Expect(mac.ValidAccount(), "valid macos:501:alice account must pass");

  Offer mac_dotted = mac;
  mac_dotted.account = "macos:4294967295:john.doe_1-a";
  ok &= Expect(mac_dotted.ValidAccount(), "max uint32 uid with punctuation username must pass");

  Offer mac_exact_184 = mac;
  mac_exact_184.account = "macos:501:" + std::string(174, 'a');
  ok &= Expect(mac_exact_184.account.size() == 184 && mac_exact_184.ValidAccount(),
               "184-byte macos account boundary must pass");

  Offer mac_over_184 = mac;
  mac_over_184.account = "macos:501:" + std::string(175, 'a');
  ok &= Expect(!mac_over_184.ValidAccount(), "185-byte macos account must be rejected");

  Offer mac_blank = mac;
  mac_blank.allow_blank = true;
  ok &= Expect(!mac_blank.ValidAccount(), "macos offer with allow_blank=true must be rejected");

  const std::vector<std::string> invalid_accounts = {
      "macos:",
      "macos:501",
      "macos:501:",
      "macos::alice",
      "macos:0:root",
      "macos:00:root",
      "macos:0501:alice",
      "macos:-501:alice",
      "macos:4294967296:alice",
      "macos:99999999999:alice",
      "macos:abc:alice",
      "macos:501:alice bob",
      "macos:501: alice",
      "macos:501:alice ",
      "macos:501:alice\tbob",
      "macos:501:alice\nbob",
      "macos:501:alice\rbob",
      std::string("macos:501:al\x00ice", 16),
      "macos:501:al\x1fice",
      "macos:501:al\x7fice",
      "macos:501:alice:extra",
      "macos:501:alice/bob",
  };
  for (const auto& bad : invalid_accounts) {
    Offer candidate = mac;
    candidate.account = bad;
    ok &= Expect(!candidate.ValidAccount(), "invalid macos account must be rejected");
  }

  // Domain separation across Windows, Linux, and macOS.
  Offer lin = mac;
  lin.account = "linux:501:alice";
  Offer win = mac;
  win.account = "S-1-5-21-1000-2000-3000-1001";
  ok &= Expect(lin.IsLinux() && !lin.IsMacos() && lin.ValidAccount(),
               "linux offer remains valid");
  ok &= Expect(!win.IsLinux() && !win.IsMacos() && win.ValidAccount(),
               "windows offer remains valid");
  ok &= Expect(mac.Transcript("route") != lin.Transcript("route") &&
                   mac.Transcript("route") != win.Transcript("route"),
               "transcripts must have distinct platform domains");
  ok &= Expect(mac.Transcript("route").find("crossdesk.macos-unlock.v1") != std::string::npos,
               "macos transcript must include crossdesk.macos-unlock.v1 domain");
  ok &= Expect(mac.Receipt("accepted") != lin.Receipt("accepted") &&
                   mac.Receipt("accepted") != win.Receipt("accepted"),
               "receipts must have distinct platform domains");
  ok &= Expect(mac.Receipt("accepted").find("crossdesk.macos-unlock.result.v1") !=
                   std::string::npos,
               "macos receipt must include crossdesk.macos-unlock.result.v1 domain");

  const std::string mac_target = crossdesk::unlock::VaultTarget(mac, "device-1");
  const std::string lin_target = crossdesk::unlock::VaultTarget(lin, "device-1");
  const std::string win_target = crossdesk::unlock::VaultTarget(win, "device-1");
  constexpr std::string_view kMacPrefix = "CrossDeck/MacUnlock/viewer/";
  ok &= Expect(mac_target.rfind(kMacPrefix, 0) == 0 &&
                   IsLowerHex(mac_target.substr(kMacPrefix.size()), 64),
               "macos VaultTarget must use CrossDeck/MacUnlock/viewer/<64-hex>");
  ok &= Expect(mac_target != lin_target && mac_target != win_target,
               "macos VaultTarget must be isolated from Linux and Windows targets");
  return ok;
}

bool TestMacosHpkeExchangeAndBlankRejection() {
  using namespace crossdesk::unlock;
  bool ok = true;

  const auto recipient = Generate();
  const std::string route = R"(["signal",false,"api.crossdesk.cn",9099,"123456789"])";
  Offer offer{"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
              "host-key-1", recipient.encoded, "macos:501:alice", false};

  // 1. Round-trip with complex ASCII + UTF-8 password.
  {
    Password secret;
    secret.text = "P@ssw0rd!#%^&*()-_=+[]{}|;:'\",.<>?/\\~`测试";
    const auto packet = Seal(offer, route, secret);
    Password opened;
    ok &= Expect(Open(recipient, offer, route, packet, opened),
                 "HPKE Open must succeed for matching macOS offer and route");
    ok &= Expect(!opened.blank && opened.text == secret.text,
                 "HPKE round-trip password must match byte-for-byte");

    // Wrong route must fail AEAD/info binding and clear output.
    Password wrong_route_out;
    wrong_route_out.text = "stale";
    ok &= Expect(!Open(recipient, offer, R"(["lan","different-binding"])", packet, wrong_route_out),
                 "HPKE Open must fail on route mismatch");
    ok &= Expect(wrong_route_out.text.empty() && !wrong_route_out.blank,
                 "failed HPKE Open must clear output password buffer");

    // Tampered account must fail.
    Offer tampered = offer;
    tampered.account = "macos:502:bob";
    Password tampered_out;
    ok &= Expect(!Open(recipient, tampered, route, packet, tampered_out),
                 "HPKE Open must fail on account mismatch");
  }

  // 2. Blank password must be refused by Seal even if allow_blank is forced true.
  {
    Password blank;
    blank.blank = true;
    Offer forced_blank = offer;
    forced_blank.allow_blank = true;
    bool threw_normal = false;
    try {
      (void)Seal(offer, route, blank);
    } catch (const std::exception&) {
      threw_normal = true;
    }
    bool threw_forced = false;
    try {
      (void)Seal(forced_blank, route, blank);
    } catch (const std::exception&) {
      threw_forced = true;
    }
    ok &= Expect(threw_normal && threw_forced,
                 "HPKE Seal must reject blank password for macOS unconditionally");
  }

  // 3. Empty non-blank password must be refused by Seal.
  {
    Password empty;
    bool threw = false;
    try {
      (void)Seal(offer, route, empty);
    } catch (const std::exception&) {
      threw = true;
    }
    ok &= Expect(threw, "HPKE Seal must reject empty password");
  }

  // 4. Forged single-NUL ciphertext must be rejected by Open on macOS.
  {
    const auto forged = ForgeSingleNulCiphertext(offer, route);
    Password opened;
    ok &= Expect(!Open(recipient, offer, route, forged, opened),
                 "HPKE Open must reject single-NUL blank encoding for macOS");
    ok &= Expect(opened.text.empty() && !opened.blank,
                 "rejected single-NUL Open must leave output empty");

    Offer forced_blank = offer;
    forced_blank.allow_blank = true;
    const auto forged_forced = ForgeSingleNulCiphertext(forced_blank, route);
    ok &= Expect(!Open(recipient, forced_blank, route, forged_forced, opened),
                 "HPKE Open must reject single-NUL even when offer.allow_blank is forced true");
  }
  return ok;
}

bool TestMacUnlockCredentialVaultCrud() {
  using namespace crossdesk::unlock;
  bool ok = true;

  crossdesk::credential_store::g_mock_vault.clear();
  crossdesk::credential_store::g_mock_available = true;

  const std::string history = "CrossDeck/WindowsUnlock/history/mac-device-01";
  Offer mac_offer{"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
                  "mac-host-key", std::string(64, 'c'), "macos:501:alice", false};
  const std::string target = VaultTarget(mac_offer, "mac-device-01");

  // 1. Offline edit before first signed offer creates a draft requiring confirmation.
  {
    Password draft;
    draft.text = "InitialMacPass!1";
    ok &= Expect(EditPassword(history, draft), "offline EditPassword for macOS should succeed");
    auto saved = LookupPassword(history, target, false);
    ok &= Expect(saved && saved->confirm && !saved->password.blank &&
                     saved->password.text == "InitialMacPass!1",
                 "LookupPassword should expose offline draft with confirm=true");

    // Accepting with remember binds history -> CrossDeck/MacUnlock/viewer/<digest>.
    ok &= Expect(FinishPassword(*saved, true, &draft),
                 "FinishPassword(accepted=true, remember) should persist macOS target");
    ok &= Expect(crossdesk::credential_store::g_mock_vault.count(target) == 1 &&
                     crossdesk::credential_store::g_mock_vault[history] == target,
                 "vault should store secret under MacUnlock target and link history");
  }

  // 2. Subsequent lookup returns silent automatic unlock credential (confirm=false).
  {
    auto saved = LookupPassword(history, target, false);
    ok &= Expect(saved && !saved->confirm && !saved->password.blank &&
                     saved->password.text == "InitialMacPass!1",
                 "remembered macOS credential should load without confirmation");
    ok &= Expect(IsCurrent(*saved), "freshly loaded SavedPassword must be current");

    // 3. Updating password while linked edits CrossDeck/MacUnlock/viewer/<digest> in place.
    Password updated;
    updated.text = "RotatedMacPass@2";
    ok &= Expect(EditPassword(history, updated),
                 "EditPassword on linked macOS account should update stored secret");
    ok &= Expect(!IsCurrent(*saved), "previous SavedPassword must become stale after edit");
    ok &= Expect(crossdesk::credential_store::g_mock_vault[target] == "RotatedMacPass@2",
                 "linked MacUnlock target should contain updated password");
  }

  // 4. Reject setting blank password on linked macOS account or via FinishPassword.
  {
    Password blank;
    blank.blank = true;
    ok &= Expect(!EditPassword(history, blank),
                 "EditPassword(blank=true) must fail for linked macOS account");
    ok &= Expect(crossdesk::credential_store::g_mock_vault[target] == "RotatedMacPass@2",
                 "failed blank edit must preserve existing macOS password");

    auto saved = LookupPassword(history, target, true);
    ok &= Expect(saved && !saved->password.blank && saved->password.text == "RotatedMacPass@2",
                 "LookupPassword(allow_blank=true) must still return real macOS password");
    ok &= Expect(!FinishPassword(*saved, true, &blank),
                 "FinishPassword must reject remembering blank password for macOS target");
  }

  // 5. Signed rejection clears the wrong saved macOS password automatically.
  {
    auto saved = LookupPassword(history, target, false);
    ok &= Expect(FinishPassword(*saved, false, nullptr),
                 "FinishPassword(accepted=false) should succeed and clear wrong password");
    ok &= Expect(crossdesk::credential_store::g_mock_vault.count(target) == 0,
                 "rejected automatic macOS unlock must erase stale target password");
  }

  // 6. Pre-existing blank draft must never be offered to a macOS target.
  {
    const std::string history2 = "CrossDeck/WindowsUnlock/history/mac-device-02";
    const std::string target2 = VaultTarget(mac_offer, "mac-device-02");
    Password blank;
    blank.blank = true;
    ok &= Expect(EditPassword(history2, blank),
                 "unlinked blank draft can exist before platform offer");
    auto saved = LookupPassword(history2, target2, true);
    ok &= Expect(saved && !saved->password.HasValue() && !saved->password.blank && !saved->confirm,
                 "macOS LookupPassword must ignore blank:pending drafts even if allow_blank=true");
  }

  // 7. ForgetPassword removes both the MacUnlock target and the history link.
  {
    Password fresh;
    fresh.text = "ForgetMeMac#3";
    auto saved = LookupPassword(history, target, false);
    ok &= Expect(FinishPassword(*saved, true, &fresh),
                 "re-save macOS password before ForgetPassword");
    ok &= Expect(crossdesk::credential_store::g_mock_vault.count(target) == 1 &&
                     crossdesk::credential_store::g_mock_vault.count(history) == 1,
                 "both target and history should exist before ForgetPassword");
    ok &= Expect(ForgetPassword(history), "ForgetPassword should succeed");
    ok &= Expect(crossdesk::credential_store::g_mock_vault.count(target) == 0 &&
                     crossdesk::credential_store::g_mock_vault.count(history) == 0,
                 "ForgetPassword must remove both MacUnlock target and history link");
  }

  // 8. Regression: Windows blank password still works.
  {
    const std::string win_history = "CrossDeck/WindowsUnlock/history/win-device-01";
    Offer win_offer{"cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc",
                    "win-host-key", std::string(64, 'd'), "S-1-5-21-1-2-3-1001", true};
    const std::string win_target = VaultTarget(win_offer, "win-device-01");
    Password blank;
    blank.blank = true;
    ok &= Expect(EditPassword(win_history, blank), "Windows blank draft should succeed");
    auto saved = LookupPassword(win_history, win_target, true);
    ok &= Expect(saved && saved->confirm && saved->password.blank,
                 "Windows LookupPassword should still support blank drafts");
    ok &= Expect(FinishPassword(*saved, true, &blank),
                 "Windows FinishPassword should still support blank password");
  }
  return ok;
}

bool TestWindowsHelloPinExchangeAndVaultCrud() {
  using namespace crossdesk::unlock;
  bool ok = true;

  // 1. Password::Valid() & mode normalization for PIN vs Password.
  {
    ok &= Expect(IsValidMode(kPasswordMode) && IsValidMode(kPinMode) &&
                     IsValidMode("") && !IsValidMode("biometric"),
                 "IsValidMode must accept password, pin, and legacy empty mode only");
    ok &= Expect(NormalizeMode("pin") == kPinMode &&
                     NormalizeMode("password") == kPasswordMode &&
                     NormalizeMode("") == kPasswordMode &&
                     NormalizeMode("unknown") == kPasswordMode,
                 "NormalizeMode must default unknown/empty to password");

    Password valid_pin;
    valid_pin.mode = kPinMode;
    valid_pin.text = "123456";
    ok &= Expect(valid_pin.IsPin() && valid_pin.Valid(), "6-digit PIN must be valid");

    Password alpha_pin;
    alpha_pin.mode = kPinMode;
    alpha_pin.text = "Pin@2026!";
    ok &= Expect(alpha_pin.Valid(), "alphanumeric PIN must be valid");

    Password blank_pin;
    blank_pin.mode = kPinMode;
    blank_pin.blank = true;
    ok &= Expect(!blank_pin.Valid(), "blank PIN must be rejected");

    Password empty_pin;
    empty_pin.mode = kPinMode;
    ok &= Expect(!empty_pin.Valid(), "empty PIN must be rejected");

    Password overlong_pin;
    overlong_pin.mode = kPinMode;
    overlong_pin.text.assign(513, '9');
    ok &= Expect(!overlong_pin.Valid(), "PIN longer than 512 bytes must be rejected");

    Password ctrl_pin;
    ctrl_pin.mode = kPinMode;
    ctrl_pin.text = "1234\n56";
    ok &= Expect(!ctrl_pin.Valid(), "PIN with control character must be rejected");
  }

  // 2. HPKE Seal / Open PIN mode round-trip & AAD tamper detection.
  {
    const auto recipient = Generate();
    const std::string route = R"(["signal",false,"api.crossdesk.cn",9099,"987654321"])";
    Offer win_offer;
    win_offer.nonce = "dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd";
    win_offer.host_key = "win-host-key-1";
    win_offer.recipient = recipient.encoded;
    win_offer.account = "S-1-5-21-1000-2000-3000-1001";
    win_offer.allow_blank = false;
    win_offer.default_mode = kPinMode;
    win_offer.password_supported = true;
    win_offer.pin_supported = true;
    win_offer.cooldown_remaining_ms = 0;
    ok &= Expect(win_offer.IsWindows() && !win_offer.IsMacos() && !win_offer.IsLinux(),
                 "Windows offer detection");

    // Password mode emits legacy wire JSON without "mode" key.
    Password pw;
    pw.text = "WinPass!123";
    const auto pw_packet = Seal(win_offer, route, pw);
    ok &= Expect(!pw_packet.contains("mode"),
                 "legacy password Seal must omit mode field for backward compatibility");
    Password opened_pw;
    ok &= Expect(Open(recipient, win_offer, route, pw_packet, opened_pw) &&
                     opened_pw.mode == kPasswordMode && !opened_pw.blank &&
                     opened_pw.text == pw.text,
                 "password Seal/Open round-trip must default mode to password");

    // Tampering password packet to claim mode=pin must fail AAD check.
    auto pw_claimed_pin = pw_packet;
    pw_claimed_pin["mode"] = kPinMode;
    Password tampered_out;
    tampered_out.text = "stale";
    ok &= Expect(!Open(recipient, win_offer, route, pw_claimed_pin, tampered_out) &&
                     tampered_out.text.empty() && tampered_out.mode == kPasswordMode,
                 "upgrading password ciphertext to mode=pin must fail HPKE AAD");

    // PIN mode emits "mode": "pin" and binds AAD "mode=pin".
    Password pin;
    pin.mode = kPinMode;
    pin.text = "246810";
    const auto pin_packet = Seal(win_offer, route, pin);
    ok &= Expect(pin_packet.contains("mode") && pin_packet["mode"] == kPinMode,
                 "PIN Seal must emit mode=pin");
    Password opened_pin;
    ok &= Expect(Open(recipient, win_offer, route, pin_packet, opened_pin) &&
                     opened_pin.IsPin() && !opened_pin.blank &&
                     opened_pin.text == "246810",
                 "PIN Seal/Open round-trip must preserve mode and text");

    // Stripping or downgrading "mode" on a PIN packet must fail AAD check.
    auto pin_stripped = pin_packet;
    pin_stripped.erase("mode");
    tampered_out.text = "stale";
    ok &= Expect(!Open(recipient, win_offer, route, pin_stripped, tampered_out) &&
                     tampered_out.text.empty(),
                 "stripping mode from PIN ciphertext must fail HPKE AAD");

    auto pin_downgraded = pin_packet;
    pin_downgraded["mode"] = kPasswordMode;
    ok &= Expect(!Open(recipient, win_offer, route, pin_downgraded, tampered_out) &&
                     tampered_out.text.empty(),
                 "downgrading PIN ciphertext to mode=password must fail HPKE AAD");

    auto pin_bad_mode = pin_packet;
    pin_bad_mode["mode"] = "smartcard";
    ok &= Expect(!Open(recipient, win_offer, route, pin_bad_mode, tampered_out),
                 "invalid mode field must be rejected");
    pin_bad_mode["mode"] = "";
    ok &= Expect(!Open(recipient, win_offer, route, pin_bad_mode, tampered_out),
                 "explicit empty mode field on wire must be rejected");

    // Non-Windows offers must reject PIN mode in both Seal and Open.
    Offer mac_offer = win_offer;
    mac_offer.account = "macos:501:alice";
    bool threw_mac_pin = false;
    try {
      (void)Seal(mac_offer, route, pin);
    } catch (const std::exception&) {
      threw_mac_pin = true;
    }
    ok &= Expect(threw_mac_pin, "Seal must reject PIN mode for macOS offers");
    ok &= Expect(!Open(recipient, mac_offer, route, pin_packet, tampered_out),
                 "Open must reject PIN mode for macOS offers");
  }

  // 3. Dual-track (password + PIN) credential vault CRUD.
  {
    crossdesk::credential_store::g_mock_vault.clear();
    crossdesk::credential_store::g_mock_available = true;

    const std::string history = "CrossDeck/WindowsUnlock/history/win-pin-device";
    Offer win_offer;
    win_offer.nonce = "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee";
    win_offer.host_key = "win-pin-host-key";
    win_offer.recipient = std::string(64, 'f');
    win_offer.account = "S-1-5-21-10-20-30-1001";
    win_offer.allow_blank = false;
    win_offer.default_mode = kPinMode;
    win_offer.password_supported = true;
    win_offer.pin_supported = true;
    const std::string target = VaultTarget(win_offer, "win-pin-device");
    const std::string pin_target = target + ":pin";

    // Offline PIN draft requires confirmation and is skipped when allow_pin=false.
    Password pin_draft;
    pin_draft.mode = kPinMode;
    pin_draft.text = "135790";
    ok &= Expect(EditPassword(history, pin_draft), "offline PIN EditPassword should succeed");

    auto skipped = LookupPassword(history, target, false, /*allow_pin=*/false);
    ok &= Expect(skipped && !skipped->password.HasValue() && !skipped->confirm,
                 "LookupPassword(allow_pin=false) must skip offline PIN draft");

    auto pending_pin = LookupPassword(history, target, false, /*allow_pin=*/true);
    ok &= Expect(pending_pin && pending_pin->confirm && pending_pin->password.IsPin() &&
                     pending_pin->password.text == "135790",
                 "LookupPassword(allow_pin=true) must return offline PIN draft with confirm=true");

    // Accepting and remembering persists PIN under <target>:pin and links history.
    ok &= Expect(FinishPassword(*pending_pin, true, &pin_draft),
                 "FinishPassword must persist accepted PIN");
    ok &= Expect(crossdesk::credential_store::g_mock_vault.count(pin_target) == 1 &&
                     crossdesk::credential_store::g_mock_vault[pin_target] == "135790",
                 "PIN secret must be stored under isolated <target>:pin key");

    // Also save a Windows password for the same device without clobbering PIN.
    Password pw_secret;
    pw_secret.mode = kPasswordMode;
    pw_secret.text = "StrongWinPass#9";
    auto pw_lookup = LookupPasswordForMode(history, target, false, kPasswordMode);
    ok &= Expect(pw_lookup && !pw_lookup->password.HasValue(),
                 "password slot should initially be empty when only PIN was saved");
    ok &= Expect(FinishPassword(*pw_lookup, true, &pw_secret),
                 "FinishPassword must save password alongside existing PIN");
    ok &= Expect(crossdesk::credential_store::g_mock_vault[target] == "StrongWinPass#9" &&
                     crossdesk::credential_store::g_mock_vault[pin_target] == "135790",
                 "password and PIN slots must coexist independently");

    // Mode-specific lookups load the right secret without confirmation.
    auto loaded_pw = LookupPasswordForMode(history, target, false, kPasswordMode);
    auto loaded_pin = LookupPasswordForMode(history, target, false, kPinMode);
    ok &= Expect(loaded_pw && !loaded_pw->confirm && loaded_pw->Mode() == kPasswordMode &&
                     loaded_pw->password.text == "StrongWinPass#9",
                 "LookupPasswordForMode(password) must return remembered password");
    ok &= Expect(loaded_pin && !loaded_pin->confirm && loaded_pin->Mode() == kPinMode &&
                     loaded_pin->password.text == "135790",
                 "LookupPasswordForMode(pin) must return remembered PIN");
    ok &= Expect(IsCurrent(*loaded_pw) && IsCurrent(*loaded_pin),
                 "both remembered password and PIN must report IsCurrent=true");

    // Rejecting PIN clears ONLY <target>:pin and preserves saved password.
    ok &= Expect(FinishPassword(*loaded_pin, false, nullptr),
                 "rejected PIN FinishPassword should succeed");
    ok &= Expect(crossdesk::credential_store::g_mock_vault.count(pin_target) == 0 &&
                     crossdesk::credential_store::g_mock_vault[target] == "StrongWinPass#9",
                 "rejected PIN must delete only <target>:pin and keep saved password intact");

    // Re-save PIN, then test ForgetPassword(history, kPinMode) and ForgetPassword(history).
    auto pin_slot = LookupPasswordForMode(history, target, false, kPinMode);
    ok &= Expect(pin_slot && FinishPassword(*pin_slot, true, &pin_draft),
                 "re-saving PIN before ForgetPassword must succeed");
    ok &= Expect(ForgetPassword(history, kPinMode),
                 "ForgetPassword(history, pin) should succeed");
    ok &= Expect(crossdesk::credential_store::g_mock_vault.count(pin_target) == 0 &&
                     crossdesk::credential_store::g_mock_vault.count(target) == 1,
                 "ForgetPassword(history, pin) must remove only PIN");

    // Re-save PIN and verify full ForgetPassword(history) removes both password and PIN.
    pin_slot = LookupPasswordForMode(history, target, false, kPinMode);
    ok &= Expect(pin_slot && FinishPassword(*pin_slot, true, &pin_draft),
                 "re-saving PIN before full ForgetPassword must succeed");
    ok &= Expect(ForgetPassword(history), "full ForgetPassword(history) should succeed");
    ok &= Expect(crossdesk::credential_store::g_mock_vault.count(target) == 0 &&
                     crossdesk::credential_store::g_mock_vault.count(pin_target) == 0 &&
                     crossdesk::credential_store::g_mock_vault.count(history) == 0,
                 "full ForgetPassword must erase password, PIN, and history link");
  }

  return ok;
}

bool TestMacUnlockHelpersAndBackoffStateMachine() {
  using namespace crossdesk::macos_unlock;
  using namespace std::chrono_literals;
  bool ok = true;

  // 1. FormatAccount helper.
  ok &= Expect(FormatAccount(501, "alice") == "macos:501:alice",
               "FormatAccount should produce macos:<uid>:<username>");
  ok &= Expect(FormatAccount(0, "root").empty(), "FormatAccount must reject uid 0");
  ok &= Expect(FormatAccount(501, "").empty(), "FormatAccount must reject empty username");
  ok &= Expect(FormatAccount(501, "alice bob").empty(), "FormatAccount must reject spaces");
  ok &= Expect(FormatAccount(501, "alice\nbob").empty(), "FormatAccount must reject controls");
  ok &= Expect(FormatAccount(501, "alice:bob").empty(), "FormatAccount must reject colons");
  ok &= Expect(FormatAccount(501, "alice/bob").empty(), "FormatAccount must reject slashes");
  ok &= Expect(FormatAccount(501, std::string(175, 'x')).empty(),
               "FormatAccount must reject accounts exceeding 184 bytes");

  // 2. OpenDirectory error classification.
  ok &= Expect(ClassifyOpenDirectoryError(kOdErrorCredentialsInvalid) ==
                   OpenDirectoryErrorKind::invalid_password,
               "OD error 5000 must classify as invalid_password");
  ok &= Expect(ClassifyOpenDirectoryError(kOdErrorCredentialsAccountTemporarilyLocked) ==
                   OpenDirectoryErrorKind::account_locked,
               "OD error 5304 must classify as account_locked");
  ok &= Expect(ClassifyOpenDirectoryError(kOdErrorCredentialsAccountLocked) ==
                   OpenDirectoryErrorKind::account_locked,
               "OD error 5305 must classify as account_locked");
  ok &= Expect(ClassifyOpenDirectoryError(kOdErrorCredentialsAccountDisabled) ==
                   OpenDirectoryErrorKind::account_locked,
               "OD error 5301 must classify as account_locked");
  ok &= Expect(ClassifyOpenDirectoryError(5103) == OpenDirectoryErrorKind::unavailable &&
                   ClassifyOpenDirectoryError(0) == OpenDirectoryErrorKind::unavailable,
               "other OD errors must classify as unavailable");

  // 3. FailureBackoff: 3 failures in 5 minutes -> 5 minute cooldown.
  {
    FailureBackoff backoff;
    const auto t0 = FailureBackoff::Clock::now();
    ok &= Expect(!backoff.IsCoolingDown(t0), "fresh backoff must not be cooling down");
    ok &= Expect(!backoff.RecordFailure(t0), "1st failure must not trigger cooldown");
    ok &= Expect(!backoff.RecordFailure(t0 + 60s), "2nd failure must not trigger cooldown");
    ok &= Expect(!backoff.IsCoolingDown(t0 + 61s), "still not cooling down after 2 failures");
    ok &= Expect(backoff.RecordFailure(t0 + 120s), "3rd failure within 5 min must trigger cooldown");
    ok &= Expect(backoff.IsCoolingDown(t0 + 120s), "cooldown active immediately after 3rd failure");
    ok &= Expect(backoff.RemainingCooldownMs(t0 + 120s) == 300000u &&
                     backoff.RemainingCooldownMs(t0 + 120s + 299s) == 1000u,
                 "RemainingCooldownMs must report exact remaining duration");
    ok &= Expect(backoff.IsCoolingDown(t0 + 120s + 299s),
                 "cooldown must remain active at 4m59s");
    ok &= Expect(!backoff.IsCoolingDown(t0 + 120s + 300s) &&
                     backoff.RemainingCooldownMs(t0 + 120s + 300s) == 0u,
                 "cooldown must expire after full 5 minutes");
  }

  // 3b. Credential rejection classifier & reentrant unlock_nonce isolation.
  {
    using namespace crossdesk::unlock;
    ok &= Expect(IsCredentialRejectionReason("password_rejected") &&
                     IsCredentialRejectionReason("pin_rejected") &&
                     IsCredentialRejectionReason("invalid_credentials") &&
                     IsCredentialRejectionReason("bad_password") &&
                     !IsCredentialRejectionReason("pin_unlock_cooldown") &&
                     !IsCredentialRejectionReason("pin_unlock_timeout") &&
                     !IsCredentialRejectionReason("desktop_not_winlogon") &&
                     !IsCredentialRejectionReason(""),
                 "IsCredentialRejectionReason must only match explicit credential rejections");
    ok &= Expect(ShouldDeleteSavedCredentialOnRejection(false, "password_rejected") &&
                     ShouldDeleteSavedCredentialOnRejection(false, "pin_rejected") &&
                     ShouldDeleteSavedCredentialOnRejection(false, "") &&
                     !ShouldDeleteSavedCredentialOnRejection(true, "password_rejected") &&
                     !ShouldDeleteSavedCredentialOnRejection(false, "pin_unlock_cooldown") &&
                     !ShouldDeleteSavedCredentialOnRejection(false, "pin_unlock_timeout") &&
                     !ShouldDeleteSavedCredentialOnRejection(false, "logon_ui_focus_not_edit"),
                 "ShouldDeleteSavedCredentialOnRejection must preserve credentials on non-credential failures");

    // Two consecutive reentrant rounds in the same session use distinct nonces & ephemeral keys.
    const auto r1 = Generate();
    const auto r2 = Generate();
    const std::string route = R"(["signal",false,"api.crossdesk.cn",9099,"123456789"])";
    Offer round1{"1111111111111111111111111111111111111111111111111111111111111111",
                 "host-key-reentrant", r1.encoded, "macos:501:alice", false};
    Offer round2{"2222222222222222222222222222222222222222222222222222222222222222",
                 "host-key-reentrant", r2.encoded, "macos:501:alice", false};
    ok &= Expect(round1.Transcript(route) != round2.Transcript(route) &&
                     round1.Receipt("accepted") != round2.Receipt("accepted"),
                 "distinct reentrant unlock_nonce rounds must have distinct transcripts & receipts");
    Password pw;
    pw.text = "ReentrantPass#42";
    const auto pkt1 = Seal(round1, route, pw);
    const auto pkt2 = Seal(round2, route, pw);
    Password out;
    ok &= Expect(Open(r1, round1, route, pkt1, out) && out.text == pw.text &&
                     Open(r2, round2, route, pkt2, out) && out.text == pw.text &&
                     !Open(r2, round2, route, pkt1, out) &&
                     !Open(r1, round2, route, pkt1, out),
                 "reentrant HPKE ciphertexts must not replay across rounds");
  }

  // 4. Sliding window pruning: failures older than 5 minutes age out.
  {
    FailureBackoff backoff;
    const auto t0 = FailureBackoff::Clock::now();
    ok &= Expect(!backoff.RecordFailure(t0), "window test: 1st failure");
    ok &= Expect(!backoff.RecordFailure(t0 + 100s), "window test: 2nd failure");
    ok &= Expect(!backoff.RecordFailure(t0 + 300s),
                 "3rd failure at t0+5min must prune t0 failure and stay open");
    ok &= Expect(!backoff.IsCoolingDown(t0 + 301s), "only 2 active failures inside window");
    ok &= Expect(backoff.RecordFailure(t0 + 350s),
                 "next failure within window makes 3 and triggers cooldown");
    backoff.RecordSuccess();
    ok &= Expect(!backoff.IsCoolingDown(t0 + 351s),
                 "RecordSuccess must immediately clear cooldown and failure history");
  }

  // 5. Explicit account-lock TriggerCooldown activates immediately.
  {
    FailureBackoff backoff;
    const auto t0 = FailureBackoff::Clock::now();
    backoff.TriggerCooldown(t0);
    ok &= Expect(backoff.IsCoolingDown(t0 + 1s), "TriggerCooldown must engage immediately");
    ok &= Expect(backoff.IsCoolingDown(t0 + 299s), "TriggerCooldown must last 5 minutes");
    ok &= Expect(!backoff.IsCoolingDown(t0 + 300s), "TriggerCooldown expires after 5 minutes");
  }

  // 6. Pure-C++ UTF-8 -> UTF-16 decoder & SIP lock-screen path validation.
  {
    std::vector<uint16_t> units;
    ok &= Expect(DecodeUtf8ToUtf16Units("Ab1!", units) &&
                     units == std::vector<uint16_t>{'A', 'b', '1', '!'},
                 "ASCII UTF-8 must decode into matching UTF-16 units");
    // BMP non-ASCII (U+4E2D) + supplementary plane emoji (U+1F600 -> D83D DE00).
    ok &= Expect(DecodeUtf8ToUtf16Units("\xE4\xB8\xAD\xF0\x9F\x98\x80", units) &&
                     units == std::vector<uint16_t>{0x4E2Du, 0xD83Du, 0xDE00u},
                 "BMP and supplementary UTF-8 must decode into exact UTF-16 units");
    ok &= Expect(!DecodeUtf8ToUtf16Units("", units) && units.empty(),
                 "empty UTF-8 password must be rejected");
    ok &= Expect(!DecodeUtf8ToUtf16Units(std::string_view("a\0b", 3), units) && units.empty(),
                 "embedded NUL must be rejected");
    ok &= Expect(!DecodeUtf8ToUtf16Units("\xC0\xAF", units) && units.empty(),
                 "overlong UTF-8 sequence must be rejected");
    ok &= Expect(!DecodeUtf8ToUtf16Units("\xED\xA0\x80", units) && units.empty(),
                 "UTF-16 surrogate code point in UTF-8 must be rejected");
    ok &= Expect(!DecodeUtf8ToUtf16Units("abcd", units, 3) && units.empty(),
                 "exceeding max_units must fail and clear output buffer");

    ok &= Expect(IsAllowedLockScreenExecutablePath(
                     "/System/Library/CoreServices/loginwindow.app/Contents/MacOS/loginwindow"),
                 "SIP loginwindow binary path must be accepted");
    ok &= Expect(IsAllowedLockScreenExecutablePath(
                     "/System/Library/CoreServices/ScreenSaverEngine.app/Contents/MacOS/ScreenSaverEngine"),
                 "SIP ScreenSaverEngine binary path must be accepted");
    ok &= Expect(!IsAllowedLockScreenExecutablePath("/Applications/loginwindow") &&
                     !IsAllowedLockScreenExecutablePath("/System/Library/../tmp/loginwindow") &&
                     !IsAllowedLockScreenExecutablePath("/System/Library/CoreServices/Finder"),
                 "non-SIP, traversal, or non-lockscreen executable paths must be rejected");
    ok &= Expect(IsSystemLibraryExecutablePath(
                     "/System/Library/PrivateFrameworks/SkyLight.framework/Resources/WindowServer"),
                 "SIP WindowServer path must classify as system library executable");
    ok &= Expect(!IsSystemLibraryExecutablePath("/Applications/Chrome.app/Contents/MacOS/Chrome") &&
                     !IsSystemLibraryExecutablePath("/System/Library/../tmp/evil"),
                 "user app or traversal path must not classify as system library executable");
  }
  return ok;
}

}  // namespace

int main() {
  bool ok = true;
  ok &= TestMacosOfferValidationAndDomains();
  ok &= TestMacosHpkeExchangeAndBlankRejection();
  ok &= TestMacUnlockCredentialVaultCrud();
  ok &= TestWindowsHelloPinExchangeAndVaultCrud();
  ok &= TestMacUnlockHelpersAndBackoffStateMachine();
  if (ok) {
    std::cout << "PASS: macOS unlock protocol, credential vault, and backoff tests\n";
  }
  return ok ? 0 : 1;
}
