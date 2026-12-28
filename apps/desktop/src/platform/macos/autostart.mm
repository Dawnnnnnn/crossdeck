#include "platform/autostart_backend.h"

#import <Foundation/Foundation.h>

#include <limits.h>
#include <mach-o/dyld.h>

#include <cstdlib>
#include <filesystem>

#include "rd_log.h"

namespace crossdesk::platform {
namespace {

const char* CocoaErrorDescription(NSError* error) {
  if (error && error.localizedDescription &&
      error.localizedDescription.UTF8String) {
    return error.localizedDescription.UTF8String;
  }
  return "unknown error";
}

std::filesystem::path AutostartPath(const std::string& app_name) {
  if (app_name.empty()) return {};
  const char* home = std::getenv("HOME");
  if (!home || !home[0]) return {};
  return std::filesystem::path(home) / "Library" / "LaunchAgents" /
         (app_name + ".plist");
}

bool ConfigureLaunchAgent(const std::string& app_name,
                          const std::string& executable_path, bool create) {
  if (app_name.empty() || executable_path.empty()) {
    LOG_ERROR("Cannot configure macOS autostart: app name or executable path is empty");
    return false;
  }
  const std::filesystem::path path = AutostartPath(app_name);
  if (path.empty()) {
    LOG_ERROR("Cannot configure macOS autostart: HOME is unavailable");
    return false;
  }

  std::error_code error;
  @autoreleasepool {
    NSString* label = @(app_name.c_str());
    NSString* executable = @(executable_path.c_str());
    NSURL* url = [NSURL fileURLWithPath:@(path.c_str())];
    NSMutableDictionary* agent = [NSMutableDictionary dictionary];
    NSArray* arguments = @[executable];
    const bool exists = std::filesystem::exists(path, error);
    if (error) {
      LOG_ERROR("Cannot inspect macOS autostart plist '{}': {} ({})",
                path.string(), error.message(), error.value());
      return false;
    }
    if (exists) {
      // Add the marker and Interactive process type without losing launchd overrides.
      NSError* read_error = nil;
      NSDictionary* existing = [NSDictionary dictionaryWithContentsOfURL:url error:&read_error];
      if (!existing) {
        if (!create) {
          LOG_ERROR("Cannot parse macOS autostart plist '{}': {}",
                    path.string(), CocoaErrorDescription(read_error));
          return false;
        }
        LOG_WARN("Replacing unreadable macOS autostart plist '{}': {}",
                 path.string(), CocoaErrorDescription(read_error));
        agent[@"Label"] = label;
        agent[@"RunAtLoad"] = @YES;
        agent[@"ProcessType"] = @"Interactive";
        arguments = @[executable, @"--autostart"];
      } else {
        id existing_arguments = existing[@"ProgramArguments"];
        const BOOL same_label = [existing[@"Label"] isEqual:label];
        const BOOL valid_arguments = [existing_arguments isKindOfClass:NSArray.class];
        NSArray* existing_array = valid_arguments ? (NSArray*)existing_arguments : nil;
        const BOOL same_executable =
            valid_arguments && existing_array.count > 0 &&
            [existing_array.firstObject isEqual:executable];
        if (!same_label || !valid_arguments || !same_executable) {
          if (!create) return true;
          // Explicitly enabling autostart updates stale/relocated app paths or
          // malformed entries to point to the current executable.
          if (same_label) {
            [agent addEntriesFromDictionary:existing];
          }
          agent[@"Label"] = label;
          agent[@"RunAtLoad"] = @YES;
          if (!agent[@"ProcessType"]) {
            agent[@"ProcessType"] = @"Interactive";
          }
          if (same_label && valid_arguments && existing_array.count > 1) {
            NSMutableArray* updated = [NSMutableArray arrayWithArray:existing_array];
            updated[0] = executable;
            if (![updated containsObject:@"--autostart"]) {
              [updated addObject:@"--autostart"];
            }
            arguments = updated;
          } else {
            arguments = @[executable, @"--autostart"];
          }
        } else {
          arguments = existing_array;
          const BOOL has_autostart = [arguments containsObject:@"--autostart"];
          const BOOL has_process_type = existing[@"ProcessType"] != nil;
          const BOOL run_at_load_enabled =
              !create || ([existing[@"RunAtLoad"] respondsToSelector:@selector(boolValue)] &&
                          [existing[@"RunAtLoad"] boolValue]);
          if ((has_autostart || (!create && arguments.count != 1)) &&
              has_process_type && run_at_load_enabled) {
            return true;
          }
          [agent addEntriesFromDictionary:existing];
          if (create) {
            agent[@"RunAtLoad"] = @YES;
          }
          if (!has_autostart && (create || arguments.count == 1)) {
            arguments = [arguments arrayByAddingObject:@"--autostart"];
          }
          if (!has_process_type) {
            agent[@"ProcessType"] = @"Interactive";
          }
        }
      }
    } else {
      if (!create) return true;
      std::filesystem::create_directories(path.parent_path(), error);
      if (error) {
        LOG_ERROR("Cannot create macOS LaunchAgents directory '{}': {} ({})",
                  path.parent_path().string(), error.message(), error.value());
        return false;
      }
      agent[@"Label"] = label;
      agent[@"RunAtLoad"] = @YES;
      agent[@"ProcessType"] = @"Interactive";
      arguments = [arguments arrayByAddingObject:@"--autostart"];
    }
    agent[@"ProgramArguments"] = arguments;
    NSError* serialize_error = nil;
    NSData* plist = [NSPropertyListSerialization
        dataWithPropertyList:agent format:NSPropertyListXMLFormat_v1_0
                     options:0 error:&serialize_error];
    if (!plist) {
      LOG_ERROR("Cannot serialize macOS autostart plist '{}': {}",
                path.string(), CocoaErrorDescription(serialize_error));
      return false;
    }
    NSError* write_error = nil;
    if (![plist writeToURL:url options:NSDataWritingAtomic error:&write_error]) {
      LOG_ERROR("Cannot write macOS autostart plist '{}': {}",
                path.string(), CocoaErrorDescription(write_error));
      return false;
    }
    return true;
  }
}

}  // namespace

std::string GetAutostartExecutablePath() {
  char path[PATH_MAX] = {};
  uint32_t size = sizeof(path);
  if (_NSGetExecutablePath(path, &size) != 0) return {};
  char resolved[PATH_MAX] = {};
  return realpath(path, resolved) ? std::string(resolved) : std::string(path);
}

bool EnableAutostart(const std::string& app_name,
                     const std::string& executable_path) {
  return ConfigureLaunchAgent(app_name, executable_path, true);
}

bool MigrateLegacyAutostart(const std::string& app_name) {
  const auto executable = GetAutostartExecutablePath();
  if (executable.empty()) {
    LOG_ERROR("Cannot migrate macOS autostart: executable path is unavailable");
    return false;
  }
  return ConfigureLaunchAgent(app_name, executable, false);
}

bool DisableAutostart(const std::string& app_name) {
  const std::filesystem::path path = AutostartPath(app_name);
  if (path.empty()) {
    LOG_ERROR("Cannot disable macOS autostart: HOME is unavailable");
    return false;
  }
  std::error_code error;
  std::filesystem::remove(path, error);
  if (error) {
    LOG_ERROR("Cannot remove macOS autostart plist '{}': {} ({})",
              path.string(), error.message(), error.value());
    return false;
  }
  return true;
}

bool IsAutostartEnabled(const std::string& app_name) {
  const std::filesystem::path path = AutostartPath(app_name);
  if (path.empty()) return false;
  std::error_code error;
  const bool enabled = std::filesystem::is_regular_file(path, error);
  if (error && error != std::errc::no_such_file_or_directory &&
      error != std::errc::not_a_directory) {
    LOG_ERROR("Cannot inspect macOS autostart plist '{}': {} ({})",
              path.string(), error.message(), error.value());
  }
  return !error && enabled;
}

}  // namespace crossdesk::platform
