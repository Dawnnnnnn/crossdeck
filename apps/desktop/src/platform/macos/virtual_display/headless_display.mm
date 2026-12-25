// Display creation adapted from Snug 2.8.0 (MIT), VirtualDisplayService.swift.
// The private CoreGraphics declarations originate from FreeDisplay via Snug.
// See apps/desktop/resources/macos/Snug-LICENSE.txt.
#import <AppKit/AppKit.h>

#include "headless_display.h"
#include "virtual_display_mode_policy.h"
#include "display_info.h"
#include "display_resolution_mac.h"
#include "display_topology_mac.h"
#include "rd_log.h"

#include <algorithm>
#include <cmath>
#include <mutex>
#include <vector>

// Look up the classes at runtime so a macOS change cannot prevent app launch.
@interface CDVirtualDisplayDescriptor : NSObject
@property(copy) NSString* name;
@property CGSize sizeInMillimeters;
@property uint32_t maxPixelsWide, maxPixelsHigh, vendorID, productID, serialNum;
@property(strong) dispatch_queue_t queue;
@end

@interface CDVirtualDisplayMode : NSObject
- (instancetype)initWithWidth:(NSUInteger)width height:(NSUInteger)height
                  refreshRate:(double)rate;
@end

@interface CDVirtualDisplaySettings : NSObject
@property unsigned int hiDPI;
@property(copy) NSArray* modes;
@end

@interface CDVirtualDisplay : NSObject
- (instancetype)initWithDescriptor:(CDVirtualDisplayDescriptor*)descriptor;
- (BOOL)applySettings:(CDVirtualDisplaySettings*)settings;
@property(readonly) CGDirectDisplayID displayID;
@end

namespace crossdesk {
namespace {

constexpr uint32_t kVendor = 0x4352;
constexpr uint32_t kProduct = 1;
constexpr uint32_t kHeadlessSerial = 1;
constexpr uint32_t kPrivacySerial = 2;

struct ActiveHeadlessRegistry {
  std::mutex mutex;
  CGDirectDisplayID display_id = kCGNullDirectDisplay;
  // Non-owning CFTypeRef cleared under mutex in Release() before retirement.
  // Callers CFRetain under mutex before using outside the lock.
  CFTypeRef display = nullptr;
  MacVirtualDisplayConfig config{};
};

ActiveHeadlessRegistry& GetActiveHeadlessRegistry() {
  static ActiveHeadlessRegistry registry;
  return registry;
}

bool MatchesDisplay(CGDirectDisplayID id, uint32_t serial) {
  return CGDisplayVendorNumber(id) == kVendor && CGDisplayModelNumber(id) == kProduct &&
         CGDisplaySerialNumber(id) == serial;
}

NSMutableArray* BuildObjcModesArray(
    Class mode_class, const std::vector<MacVirtualDisplayModeSpec>& specs) {
  NSMutableArray* modes = [NSMutableArray arrayWithCapacity:specs.size()];
  for (const auto& spec : specs) {
    CDVirtualDisplayMode* mode = [(CDVirtualDisplayMode*)[mode_class alloc]
        initWithWidth:spec.width
               height:spec.height
          refreshRate:static_cast<double>(spec.refresh_hz)];
    if (mode) {
      [modes addObject:mode];
    }
  }
  return modes;
}

bool ApplyVirtualDisplaySettingsWithFallback(
    CDVirtualDisplay* screen, Class settings_class, Class mode_class,
    const MacVirtualDisplayConfig& config, bool* out_applied_hidpi = nullptr) {
  if (!screen || !settings_class || !mode_class) return false;

  const auto try_apply = [&](const std::vector<int>& rates, bool hidpi,
                             bool baseline_only) -> bool {
    MacVirtualDisplayConfig attempt_cfg = config;
    attempt_cfg.hidpi = hidpi;
    if (baseline_only) {
      attempt_cfg.preferred_width = 1920u;
      attempt_cfg.preferred_height = 1080u;
      attempt_cfg.preferred_refresh_hz = 60;
      attempt_cfg.custom_resolutions.clear();
    }
    const auto specs = BuildMacVirtualDisplayModes(attempt_cfg, rates);
    NSMutableArray* objc_modes = BuildObjcModesArray(mode_class, specs);
    if (objc_modes.count == 0) return false;

    CDVirtualDisplaySettings* settings = [[settings_class alloc] init];
    if (!settings) return false;
    settings.hiDPI = hidpi ? 1u : 0u;
    settings.modes = objc_modes;
    if ([screen applySettings:settings]) {
      if (out_applied_hidpi) *out_applied_hidpi = hidpi;
      return true;
    }
    return false;
  };

  const std::vector<int> full_rates(kMacVirtualDisplayRefreshRates.begin(),
                                    kMacVirtualDisplayRefreshRates.end());
  const std::vector<int> standard_rates(
      kMacVirtualDisplayStandardRefreshRates.begin(),
      kMacVirtualDisplayStandardRefreshRates.end());
  const std::vector<int> base_60_rate = {60};

  // Stage 1: Full 30/60/90/120/144Hz + multi-aspect + requested HiDPI.
  if (try_apply(full_rates, config.hidpi, false)) return true;
  // Stage 2: 30/60/90/120Hz + multi-aspect + requested HiDPI.
  if (try_apply(standard_rates, config.hidpi, false)) return true;
  // Stage 3: 60Hz + multi-aspect + requested HiDPI.
  if (try_apply(base_60_rate, config.hidpi, false)) return true;
  // Stage 4: If HiDPI was rejected by WindowServer on this OS/GPU, fall back to
  // non-HiDPI while keeping full 30/60/90/120/144Hz and multi-aspect modes.
  if (config.hidpi) {
    if (try_apply(full_rates, false, false)) return true;
    if (try_apply(standard_rates, false, false)) return true;
    if (try_apply(base_60_rate, false, false)) return true;
  }
  // Stage 5: Ultimate baseline 1080p60 compatibility fallback.
  return try_apply(base_60_rate, false, true);
}

CDVirtualDisplay* CreateDisplay(unsigned serial,
                                const MacVirtualDisplayConfig& config,
                                bool* out_applied_hidpi = nullptr) {
  Class descriptor_class = NSClassFromString(@"CGVirtualDisplayDescriptor");
  Class mode_class = NSClassFromString(@"CGVirtualDisplayMode");
  Class settings_class = NSClassFromString(@"CGVirtualDisplaySettings");
  Class display_class = NSClassFromString(@"CGVirtualDisplay");
  if (!descriptor_class || !mode_class || !settings_class || !display_class)
    return nil;

  @try {
    const std::vector<int> full_rates(kMacVirtualDisplayRefreshRates.begin(),
                                      kMacVirtualDisplayRefreshRates.end());
    const auto preview_modes = BuildMacVirtualDisplayModes(config, full_rates);
    const auto bounds = ComputeMacVirtualDisplayBounds(
        preview_modes, config.hidpi, config.preferred_width,
        config.preferred_height);

    CDVirtualDisplayDescriptor* descriptor = [[descriptor_class alloc] init];
    descriptor.name = @(kCrossDeskVirtualDisplayName);
    descriptor.maxPixelsWide = bounds.max_pixels_wide;
    descriptor.maxPixelsHigh = bounds.max_pixels_high;
    descriptor.sizeInMillimeters = CGSizeMake(bounds.width_mm, bounds.height_mm);
    // Stable identity, distinct from standalone Snug screens.
    descriptor.vendorID = kVendor;
    descriptor.productID = kProduct;
    descriptor.serialNum = serial;
    if ([descriptor respondsToSelector:@selector(setQueue:)]) {
      descriptor.queue = dispatch_get_main_queue();
    }

    CDVirtualDisplay* screen = [(CDVirtualDisplay*)[display_class alloc]
        initWithDescriptor:descriptor];
    if (!screen) return nil;
    if (!ApplyVirtualDisplaySettingsWithFallback(
            screen, settings_class, mode_class, config, out_applied_hidpi)) {
      return nil;
    }
    return screen;
  } @catch (NSException* exception) {
    LOG_WARN("macOS virtual display API failed: {}",
             exception.name ? exception.name.UTF8String : "unknown");
    return nil;
  }
}

// A monitorless Mac can report a 1080p synthetic output instead of an empty
// list. Leave all other outputs (including sleeping panels and Snug) alone.
bool IsSystemPlaceholder(CGDirectDisplayID id) {
  return !CGDisplayIsBuiltin(id) && CGDisplayVendorNumber(id) == 0x756e6b6e &&
         CGDisplayModelNumber(id) == 0x76697274;  // 'unkn' / 'virt'
}

}  // namespace

CFTypeRef CreateMacPrivacyVirtualDisplay(CGDirectDisplayID& id, bool hidpi) {
  MacVirtualDisplayConfig config{};
  config.preferred_width = 1920u;
  config.preferred_height = 1080u;
  config.preferred_refresh_hz = 60;
  config.hidpi = hidpi;
  auto* screen = CreateDisplay(kPrivacySerial, config);
  if (!screen) return nullptr;
  id = screen.displayID;
  return CFBridgingRetain(screen);
}

MacHeadlessDisplay::~MacHeadlessDisplay() { Release(); }

const char* MacHeadlessDisplay::NameFor(CGDirectDisplayID id) {
  return MatchesDisplay(id, kHeadlessSerial) ? kCrossDeskVirtualDisplayName : nullptr;
}

bool MacHeadlessDisplay::IsPrivacyDisplay(CGDirectDisplayID id) {
  return MatchesDisplay(id, kPrivacySerial);
}

bool MacHeadlessDisplay::InjectCustomModeForDisplay(CGDirectDisplayID id,
                                                    uint32_t width,
                                                    uint32_t height,
                                                    int refresh_hz,
                                                    bool hidpi) {
  if (!NameFor(id)) return false;
  const auto [clean_w, clean_h] = SanitizeMacVirtualDisplaySize(width, height);
  if (clean_w == 0 || clean_h == 0) return false;

  CDVirtualDisplay* strong_screen = nil;
  MacVirtualDisplayConfig updated_config{};
  {
    auto& registry = GetActiveHeadlessRegistry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    if (registry.display_id != id || !registry.display) return false;
    strong_screen = CFBridgingRelease(CFRetain(registry.display));
    if (!strong_screen) return false;
    updated_config = registry.config;
    updated_config.preferred_width = clean_w;
    updated_config.preferred_height = clean_h;
    updated_config.preferred_refresh_hz =
        SelectMacVirtualDisplayRefreshHz(refresh_hz);
    updated_config.hidpi = hidpi;
    const auto pair = std::make_pair(clean_w, clean_h);
    if (std::find(updated_config.custom_resolutions.begin(),
                  updated_config.custom_resolutions.end(),
                  pair) == updated_config.custom_resolutions.end()) {
      if (updated_config.custom_resolutions.size() >= 16) {
        updated_config.custom_resolutions.erase(
            updated_config.custom_resolutions.begin());
      }
      updated_config.custom_resolutions.push_back(pair);
    }
  }

  Class mode_class = NSClassFromString(@"CGVirtualDisplayMode");
  Class settings_class = NSClassFromString(@"CGVirtualDisplaySettings");
  if (!mode_class || !settings_class) return false;

  @autoreleasepool {
    @try {
      bool applied_hidpi = hidpi;
      if (!ApplyVirtualDisplaySettingsWithFallback(
              strong_screen, settings_class, mode_class, updated_config,
              &applied_hidpi)) {
        return false;
      }
      updated_config.hidpi = applied_hidpi;
      auto& registry = GetActiveHeadlessRegistry();
      std::lock_guard<std::mutex> lock(registry.mutex);
      if (registry.display_id == id) {
        registry.config = std::move(updated_config);
      }
      LOG_INFO("Injected custom macOS virtual display mode: id={}, {}x{}@{}Hz, hidpi={}",
               id, clean_w, clean_h,
               SelectMacVirtualDisplayRefreshHz(refresh_hz), applied_hidpi);
      return true;
    } @catch (NSException* exception) {
      LOG_WARN("macOS virtual display dynamic mode injection failed: {}",
               exception.name ? exception.name.UTF8String : "unknown");
      return false;
    }
  }
}

void MacHeadlessDisplay::SetHiDpiEnabled(bool enabled) {
  if (hidpi_enabled_ == enabled) return;
  hidpi_enabled_ = enabled;
  if (display_ && display_id_ != kCGNullDirectDisplay) {
    (void)InjectCustomModeForDisplay(display_id_, preferred_width_,
                                     preferred_height_, preferred_refresh_hz_,
                                     hidpi_enabled_);
  }
}

bool MacHeadlessDisplay::RequestCustomMode(uint32_t width, uint32_t height,
                                           int refresh_hz, bool hidpi) {
  const auto [clean_w, clean_h] = SanitizeMacVirtualDisplaySize(width, height);
  if (clean_w == 0 || clean_h == 0) return false;
  const int clean_hz = SelectMacVirtualDisplayRefreshHz(refresh_hz);
  preferred_width_ = clean_w;
  preferred_height_ = clean_h;
  preferred_refresh_hz_ = clean_hz;
  hidpi_enabled_ = hidpi;
  const auto pair = std::make_pair(clean_w, clean_h);
  if (std::find(custom_resolutions_.begin(), custom_resolutions_.end(), pair) ==
      custom_resolutions_.end()) {
    if (custom_resolutions_.size() >= 16) {
      custom_resolutions_.erase(custom_resolutions_.begin());
    }
    custom_resolutions_.push_back(pair);
  }
  if (!display_ || display_id_ == kCGNullDirectDisplay) {
    return true;  // Persisted for the next virtual display creation.
  }
  return InjectCustomModeForDisplay(display_id_, clean_w, clean_h, clean_hz,
                                    hidpi);
}

void MacHeadlessDisplay::Release() {
  if (display_) {
    {
      auto& registry = GetActiveHeadlessRegistry();
      std::lock_guard<std::mutex> lock(registry.mutex);
      if (registry.display_id == display_id_) {
        registry.display_id = kCGNullDirectDisplay;
        registry.display = nullptr;
      }
    }
    // Snug waits at least 2.5 s before retiring a newly created screen. A
    // rapid settings toggle must not tear it down mid-registration in WindowServer.
    CFTypeRef retiring = display_;
    display_ = nullptr;
    LOG_INFO("Retiring macOS headless virtual display: id={}", display_id_);
    display_id_ = kCGNullDirectDisplay;
    const auto delay = std::chrono::duration_cast<std::chrono::nanoseconds>(
        release_after_ - std::chrono::steady_clock::now());
    if (delay.count() > 0) {
      dispatch_after(dispatch_time(DISPATCH_TIME_NOW, delay.count()),
                     dispatch_get_main_queue(), ^{ CFRelease(retiring); });
    } else {
      CFRelease(retiring);
    }
  }
  next_check_ = {};
}

void MacHeadlessDisplay::Update(bool enabled, bool capturing, int frame_rate) {
  if (!enabled && !capturing) {
    Release();
    return;
  }
  if (!enabled && !display_) return;
  const auto now = std::chrono::steady_clock::now();
  if (now < next_check_) return;
  next_check_ = now + std::chrono::seconds(2);

  std::vector<CGDirectDisplayID> ids;
  if (!GetMacOnlineDisplays(ids)) return;
  // The privacy guard temporarily disables the original outputs and restores
  // them before releasing its own screen. Leave that transition alone.
  if (std::any_of(ids.begin(), ids.end(), IsPrivacyDisplay)) return;
  // An exclusive display can evict our screen during a live session. AppKit
  // may have announced the switch before the new output became available.
  if (display_ && (std::find(ids.begin(), ids.end(), display_id_) == ids.end() ||
                   !NameFor(display_id_))) {
    const auto retired = display_id_;
    Release();
    next_check_ = now + std::chrono::seconds(2);
    [NSNotificationCenter.defaultCenter postNotificationName:@"CrossDeskHeadlessDisplayLost"
                                                      object:nil
                                                    userInfo:@{@"retiredDisplayID": @(retired)}];
    return;  // Let the new layout settle before considering another screen.
  }
  if (!enabled) return;
  for (const auto id : ids) {
    if (id == display_id_ || IsSystemPlaceholder(id)) continue;
    // Keep a still-online negotiated display until the last viewer leaves.
    if (display_ && !capturing) Release();
    return;
  }
  const int refresh = SelectMacVirtualDisplayRefreshHz(frame_rate);
  preferred_refresh_hz_ = refresh;
  if (display_) {
    if (CGDisplayIsActive(display_id_) != 1) return;
    CGDisplayModeRef current = CGDisplayCopyDisplayMode(display_id_);
    if (current) {
      const bool needs_change =
          std::abs(CGDisplayModeGetRefreshRate(current) - refresh) >= 0.5;
      CGDisplayModeRelease(current);
      if (!needs_change) return;
      MacResolutionModes modes(display_id_);
      if (const auto mode = modes.AtRefreshRate(refresh)) {
        CGDisplaySetDisplayMode(display_id_, mode, nullptr);
      }
    }
    return;
  }
  @autoreleasepool {
    MacVirtualDisplayConfig config{};
    config.preferred_width = preferred_width_;
    config.preferred_height = preferred_height_;
    config.preferred_refresh_hz = refresh;
    config.hidpi = hidpi_enabled_;
    config.custom_resolutions = custom_resolutions_;
    bool applied_hidpi = hidpi_enabled_;
    CDVirtualDisplay* screen =
        CreateDisplay(kHeadlessSerial, config, &applied_hidpi);
    if (screen) {
      display_ = CFBridgingRetain(screen);
      display_id_ = screen.displayID;
      hidpi_enabled_ = applied_hidpi;
      config.hidpi = applied_hidpi;
      {
        auto& registry = GetActiveHeadlessRegistry();
        std::lock_guard<std::mutex> lock(registry.mutex);
        registry.display_id = display_id_;
        registry.display = display_;
        registry.config = std::move(config);
      }
      release_after_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(2500);
      LOG_INFO("Created macOS headless virtual display: id={}, {}x{}@{}Hz, hidpi={}",
               display_id_, preferred_width_, preferred_height_, refresh,
               applied_hidpi);
    } else {
      LOG_WARN("Could not create macOS headless virtual display; keeping system output");
    }
  }
  // Allow WindowServer to publish the new screen; rate-limit failed attempts.
  next_check_ = now + std::chrono::seconds(8);
}

}  // namespace crossdesk
