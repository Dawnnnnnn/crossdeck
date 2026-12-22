#include <cstdlib>
#include <iostream>

#include "runtime/disconnect_lock_policy.h"
#include "runtime/privacy_session_policy.h"

int main() {
  using namespace std::chrono_literals;
  using Policy = crossdesk::DisconnectLockPolicy;
  using Request = Policy::Request;
  const Policy::Clock::time_point start{};
  const auto expect = [](bool ok, const char* message) {
    if (!ok) {
      std::cerr << message << '\n';
      std::exit(1);
    }
  };

  Policy automatic;
  automatic.Connected("a");
  automatic.Connected("b");
  automatic.Disconnected("a", true, true);
  expect(automatic.TakeRequest(true) == Request::none, "another controller is still connected");
  automatic.Disconnected("b", true, true);
  automatic.Disconnected("b", true, false);
  expect(automatic.TakeRequest(true) == Request::lock_and_sleep_displays,
         "preserve the active privacy mode across repeated disconnects");
  expect(automatic.TakeRequest(true) == Request::none, "consume the lock only once");
  automatic.Connected("a");
  automatic.Disconnected("a", true, false);
  expect(automatic.TakeRequest(true) == Request::lock, "regular lock must leave displays alone");
  automatic.Connected("a");
  automatic.Disconnected("a", false, true);
  expect(automatic.TakeRequest(true) == Request::none, "plain disconnect must restore displays");
  automatic.Connected("a");
  automatic.Disconnected("a", true, true);
  automatic.Connected("a");
  expect(automatic.TakeRequest(true) == Request::none, "reconnect cancels automatic lock");
  automatic.Disconnected("a", true, true);
  expect(automatic.TakeRequest(false) == Request::none, "respect a changed lock policy");
  expect(!automatic.ShouldCheckDisplaySleep(start), "no sleep before the OS accepts a lock");

  Policy manual;
  manual.Connected("a");
  manual.ScheduleDisplaySleep(start);
  expect(!manual.ShouldCheckDisplaySleep(start), "wait for the manual disconnect");
  manual.Disconnected("a", false);
  expect(manual.ShouldCheckDisplaySleep(start), "check after the last controller leaves");
  expect(!manual.TakeDisplaySleep(false, true, 1, start), "wait for actual lock");
  expect(!manual.ShouldCheckDisplaySleep(start + 10ms), "throttle desktop queries");
  expect(!manual.TakeDisplaySleep(true, false, 1, start + 1s), "wait for the display guard");
  expect(!manual.TakeDisplaySleep(true, true, 1, start + 2s), "allow restored displays to settle");
  expect(manual.TakeDisplaySleep(true, true, 1, start + 3s), "sleep restored displays while locked");
  expect(!manual.ShouldCheckDisplaySleep(start + 4s), "do not put displays back to sleep after wake");

  const auto settling = [&] {
    Policy pending;
    pending.ScheduleDisplaySleep(start);
    expect(!pending.TakeDisplaySleep(true, true, 1, start), "allow the lock screen to settle");
    return pending;
  };
  auto input = settling();
  expect(!input.TakeDisplaySleep(true, true, 2, start + 1s), "input cancels sleep");
  expect(!input.ShouldCheckDisplaySleep(start + 2s), "input cancellation must be permanent");
  auto unlocked = settling();
  expect(!unlocked.TakeDisplaySleep(false, true, 1, start + 1s), "unlock cancels sleep");
  expect(!unlocked.ShouldCheckDisplaySleep(start + 2s), "a later lock must not trigger sleep");
  auto reconnect = settling();
  reconnect.Connected("new");
  reconnect.Disconnected("new", false);
  expect(!reconnect.TakeDisplaySleep(true, true, 1, start + 1s), "a quick reconnect cancels sleep");
  auto expired = settling();
  expect(!expired.TakeDisplaySleep(true, true, 1, start + 11s), "discard a late lock query");
  auto changing = settling();
  expect(!changing.TakeDisplaySleep(true, false, 1, start + 1s), "display recovery resumed");
  expect(!changing.TakeDisplaySleep(true, true, 1, start + 2s), "restart the settling interval");
  expect(changing.TakeDisplaySleep(true, true, 1, start + 3s), "the layout has stabilized");

  // File-transfer-only sessions must not lock on disconnect or interfere with desktop controllers.
  {
    Policy ft;
    ft.Connected("ft1");
    ft.SetFileTransferOnly("ft1", true);
    expect(ft.IsFileTransferOnly("ft1"), "controller marked file-transfer-only");
    expect(!ft.HasInteractiveControllers(), "no interactive controller active");
    ft.Disconnected("ft1", true, false);
    expect(ft.TakeRequest(true) == Request::none, "file-only disconnect must not trigger lock");

    // Early metadata before Connected.
    ft.SetFileTransferOnly("ft2", true);
    ft.Connected("ft2");
    expect(ft.IsFileTransferOnly("ft2") && !ft.HasInteractiveControllers(),
           "early file-only flag must take effect on Connected");
    ft.Disconnected("ft2", true, true);
    expect(ft.TakeRequest(true) == Request::none, "early file-only disconnect must not trigger lock");

    // Hot-upgrade from file-transfer-only to remote desktop restores disconnect lock.
    ft.Connected("ft3");
    ft.SetFileTransferOnly("ft3", true);
    ft.SetFileTransferOnly("ft3", false);
    expect(!ft.IsFileTransferOnly("ft3") && ft.IsOnlyController("ft3"),
           "upgraded controller must become interactive");
    ft.Disconnected("ft3", true, false);
    expect(ft.TakeRequest(true) == Request::lock,
           "upgraded desktop session must lock on disconnect");

    // Coexistence with an interactive desktop controller.
    ft.Connected("desk");
    ft.Connected("ft4");
    ft.SetFileTransferOnly("ft4", true);
    expect(ft.IsOnlyController("desk") && !ft.HasMultipleControllers(),
           "file-only session must not count as another interactive controller");
    ft.Disconnected("ft4", true, false);
    expect(ft.TakeRequest(true) == Request::none,
           "file-only disconnect must leave desktop session intact");
    ft.Disconnected("desk", true, false);
    expect(ft.TakeRequest(true) == Request::lock,
           "desktop controller disconnect must still trigger lock");
  }

  // Privacy session policy: file-transfer-only controllers neither trigger nor block privacy screen.
  {
    crossdesk::PrivacySessionPolicy privacy;
    expect(!privacy.Connected("ft1", true), "wait for host info");
    expect(!privacy.SetFileTransferOnly("ft1", true, true), "file-only must not auto-enable privacy");
    expect(!privacy.SetSupported("ft1", true), "file-only support report must not auto-enable privacy");
    expect(!privacy.CanEnable() && !privacy.Supports("ft1"),
           "file-only session alone must not allow privacy screen");

    // Interactive desktop controller joins alongside file-only session.
    expect(!privacy.Connected("desk", true), "interactive controller awaits support flag");
    expect(privacy.SetSupported("desk", true), "first interactive controller should auto-enable privacy");
    expect(privacy.CanEnable() && privacy.Supports("desk") && !privacy.Supports("ft1"),
           "file-only session must not block interactive controller privacy screen");

    // Interactive controller leaves while file-only stays connected -> privacy must disable.
    privacy.Disconnected("desk");
    expect(!privacy.CanEnable() && !privacy.HasInteractiveControllers(),
           "leaving only file-only controller must disable privacy");

    // Remaining file-only session hot-upgrades to remote desktop -> auto-enables privacy.
    expect(privacy.SetFileTransferOnly("ft1", false, true),
           "upgraded controller with cached privacy support should auto-enable privacy");
    expect(privacy.CanEnable() && privacy.Supports("ft1"),
           "upgraded controller should now support privacy screen");
    privacy.Disconnected("ft1");
    expect(!privacy.CanEnable(), "no controllers left");
  }

  // Generalized no-screen-only (tunnel-only / port-forwarding) sessions must
  // neither lock on disconnect nor trigger/block privacy screen, while hot
  // upgrade to remote desktop restores both policies seamlessly.
  {
    Policy tun;
    tun.Connected("tun1");
    tun.SetNoScreenOnly("tun1", true);
    expect(tun.IsNoScreenOnly("tun1") && !tun.HasInteractiveControllers(),
           "tunnel-only controller must not be counted as interactive");
    tun.Disconnected("tun1", true, false);
    expect(tun.TakeRequest(true) == Request::none,
           "tunnel-only disconnect must not trigger screen lock");

    // Early tunnel_only flag received before Connected.
    tun.SetNoScreenOnly("tun2", true);
    tun.Connected("tun2");
    expect(tun.IsNoScreenOnly("tun2") && !tun.HasInteractiveControllers(),
           "early tunnel-only flag must take effect on Connected");
    tun.Disconnected("tun2", true, true);
    expect(tun.TakeRequest(true) == Request::none,
           "early tunnel-only disconnect must not trigger lock or display sleep");

    // Hot-upgrade from tunnel-only to desktop restores disconnect lock.
    tun.Connected("tun3");
    tun.SetNoScreenOnly("tun3", true);
    tun.SetNoScreenOnly("tun3", false);
    expect(!tun.IsNoScreenOnly("tun3") && tun.IsOnlyController("tun3"),
           "hot-upgraded tunnel session must become interactive");
    tun.Disconnected("tun3", true, false);
    expect(tun.TakeRequest(true) == Request::lock,
           "hot-upgraded tunnel session must lock on disconnect");

    // Coexistence of interactive desktop + tunnel-only session.
    tun.Connected("desk");
    tun.Connected("tun4");
    tun.SetNoScreenOnly("tun4", true);
    expect(tun.IsOnlyController("desk") && !tun.HasMultipleControllers(),
           "tunnel-only session must not block single-controller desktop lock");
    tun.Disconnected("tun4", true, false);
    expect(tun.TakeRequest(true) == Request::none,
           "tunnel-only disconnect must not trigger lock while desktop active");
    tun.Disconnected("desk", true, false);
    expect(tun.TakeRequest(true) == Request::lock,
           "desktop disconnect after tunnel-only leaves must trigger lock");
  }

  {
    crossdesk::PrivacySessionPolicy privacy;
    privacy.RememberNoScreenOnly("tun1", true);
    expect(!privacy.Connected("tun1", true), "tunnel-only must wait and not enable privacy");
    expect(!privacy.SetSupported("tun1", true),
           "tunnel-only support report must not auto-enable privacy");
    expect(privacy.IsNoScreenOnly("tun1") && !privacy.HasInteractiveControllers() &&
               !privacy.CanEnable(),
           "tunnel-only session alone must not allow privacy screen");

    expect(!privacy.Connected("desk", true), "interactive desktop awaits support");
    expect(privacy.SetSupported("desk", true),
           "desktop controller should auto-enable privacy alongside tunnel-only peer");
    expect(privacy.CanEnable() && privacy.Supports("desk") && !privacy.Supports("tun1"),
           "tunnel-only peer must not block desktop privacy screen");

    privacy.Disconnected("desk");
    expect(!privacy.CanEnable() && !privacy.HasInteractiveControllers(),
           "leaving only tunnel-only peer must disable privacy");

    expect(privacy.SetNoScreenOnly("tun1", false, true),
           "hot-upgraded tunnel peer with cached support should auto-enable privacy");
    expect(privacy.CanEnable() && privacy.Supports("tun1"),
           "hot-upgraded tunnel peer should support privacy screen");
    privacy.Disconnected("tun1");
    expect(!privacy.CanEnable(), "no controllers left after tunnel disconnect");
  }

  // Remote-update-only and extended-display-only sessions must neither lock
  // on disconnect nor interfere with interactive desktop sessions, and active
  // extended virtual displays must remain mutually exclusive with privacy screen.
  {
    Policy ru;
    ru.Connected("ru1");
    ru.SetRemoteUpdateOnly("ru1", true);
    expect(ru.IsNoScreenOnly("ru1") && ru.IsRemoteUpdateOnly("ru1") &&
               !ru.HasInteractiveControllers(),
           "remote-update-only session must be non-interactive and no-screen");
    ru.Disconnected("ru1", true, true);
    expect(ru.TakeRequest(true) == Request::none,
           "remote-update-only disconnect must not lock or sleep displays");

    // Early remote_update_only metadata before Connected.
    ru.SetRemoteUpdateOnly("ru2", true);
    ru.Connected("ru2");
    expect(ru.IsNoScreenOnly("ru2") && ru.IsRemoteUpdateOnly("ru2") &&
               !ru.HasInteractiveControllers(),
           "early remote-update-only flag must take effect on Connected");
    ru.Disconnected("ru2", true, false);
    expect(ru.TakeRequest(true) == Request::none,
           "early remote-update-only disconnect must not trigger lock");

    // Coexistence with an interactive desktop session.
    ru.Connected("desk");
    ru.Connected("ru3");
    ru.SetRemoteUpdateOnly("ru3", true);
    expect(ru.IsOnlyController("desk") && !ru.HasMultipleControllers(),
           "remote-update-only must not count as a second interactive controller");
    ru.Disconnected("ru3", true, false);
    expect(ru.TakeRequest(true) == Request::none,
           "remote-update-only disconnect must leave desktop session intact");
    ru.Disconnected("desk", true, false);
    expect(ru.TakeRequest(true) == Request::lock,
           "desktop controller disconnect must still trigger lock");

    // Extended-display-only controller: never triggers disconnect lock.
    Policy ext;
    ext.Connected("ext1");
    ext.SetExtendedDisplayOnly("ext1", true);
    expect(ext.IsExtendedDisplayOnly("ext1") && !ext.IsNoScreenOnly("ext1") &&
               !ext.HasInteractiveControllers(),
           "extended-display-only must not count as interactive or no-screen");
    ext.Disconnected("ext1", true, true);
    expect(ext.TakeRequest(true) == Request::none,
           "extended-display-only disconnect must not lock host");

    // Early extended_display_only flag before Connected.
    ext.SetExtendedDisplayOnly("ext2", true);
    ext.Connected("ext2");
    expect(ext.IsExtendedDisplayOnly("ext2") && !ext.HasInteractiveControllers(),
           "early extended-display-only flag must take effect on Connected");
    ext.Disconnected("ext2", true, false);
    expect(ext.TakeRequest(true) == Request::none,
           "early extended-display-only disconnect must not lock host");

    // Coexistence with desktop controller & hot-upgrade restoration.
    ext.Connected("desk");
    ext.Connected("ext3");
    ext.SetExtendedDisplayOnly("ext3", true);
    expect(ext.IsOnlyController("desk") && !ext.HasMultipleControllers(),
           "extended-display-only must not interfere with single-controller lock");
    ext.Disconnected("desk", true, false);
    expect(ext.TakeRequest(true) == Request::lock,
           "desktop disconnect with extended-display-only remaining must still lock");
    ext.SetExtendedDisplayOnly("ext3", false);
    expect(!ext.IsExtendedDisplayOnly("ext3") && ext.IsOnlyController("ext3"),
           "clearing extended-display-only must restore interactive status");
    ext.Disconnected("ext3", true, false);
    expect(ext.TakeRequest(true) == Request::lock,
           "upgraded controller must lock on disconnect");
  }

  {
    crossdesk::PrivacySessionPolicy privacy;
    privacy.RememberRemoteUpdateOnly("ru1", true);
    expect(!privacy.Connected("ru1", true),
           "remote-update-only must not auto-enable privacy");
    expect(privacy.IsNoScreenOnly("ru1") && privacy.IsRemoteUpdateOnly("ru1") &&
               !privacy.HasInteractiveControllers() && !privacy.CanEnable() &&
               !privacy.Supports("ru1") &&
               !privacy.AllowsRemoteApp("ru1", false, false, false),
           "remote-update-only must stay excluded from privacy and RemoteApp");
    privacy.SetNoScreenOnly("ru1", false, false);
    expect(!privacy.IsNoScreenOnly("ru1") && !privacy.IsRemoteUpdateOnly("ru1"),
           "lifting no-screen must also clear remote-update-only");
    privacy.Disconnected("ru1");

    // Extended-display-only exclusion and strict privacy mutual exclusion.
    privacy.RememberExtendedDisplayOnly("ext1", true);
    expect(!privacy.Connected("ext1", true),
           "extended-display-only must not auto-enable privacy");
    expect(privacy.IsExtendedDisplayOnly("ext1") &&
               !privacy.IsNoScreenOnly("ext1") &&
               !privacy.HasInteractiveControllers() && !privacy.CanEnable() &&
               !privacy.Supports("ext1") &&
               !privacy.AllowsRemoteApp("ext1", false, false, false),
           "extended-display-only must be excluded from desktop privacy and RemoteApp");

    expect(!privacy.Connected("desk", true),
           "interactive desktop awaits privacy support");
    expect(privacy.SetSupported("desk", true),
           "desktop controller should allow privacy alongside idle ext-only peer");
    expect(privacy.CanEnable(), "privacy should be allowed before extended display mounts");

    privacy.SetExtendedDisplayActive("ext1", true);
    expect(privacy.HasActiveExtendedDisplay() &&
               privacy.IsExtendedDisplayActive("ext1") && !privacy.CanEnable(),
           "active extended display must mutually exclude privacy screen");

    // Grace period: controller disconnect keeps extended display mounted until
    // explicitly torn down.
    privacy.Disconnected("ext1");
    expect(privacy.HasActiveExtendedDisplay() && !privacy.CanEnable(),
           "mounted extended display during grace period must still block privacy");

    privacy.SetExtendedDisplayActive("ext1", false);
    expect(!privacy.HasActiveExtendedDisplay() && privacy.CanEnable(),
           "tearing down extended display must restore privacy eligibility");
    privacy.Disconnected("desk");
    expect(!privacy.CanEnable(), "no controllers left");
  }

  std::cout << "Disconnect lock and privacy policy checks passed\n";
}
