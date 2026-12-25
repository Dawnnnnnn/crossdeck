#include "log.h"
#include "minirtc.h"

#include <spdlog/async.h>
#include <spdlog/sinks/dist_sink.h>

#include <filesystem>
#include <system_error>

namespace minirtc {
namespace {
std::string g_log_dir = "logs";
std::mutex g_logger_mutex;
std::mutex g_configuration_mutex;
std::shared_ptr<spdlog::sinks::dist_sink_mt> g_output;
std::shared_ptr<spdlog::details::thread_pool> g_log_pool;
std::shared_ptr<spdlog::logger> g_logger;
bool g_logger_configured = false;
bool g_log_dir_configured = false;
MiniRtcOnLog g_callback = nullptr;
void* g_callback_data = nullptr;
MiniRtcLogLevel g_level = SPDLOG_ACTIVE_LEVEL <= SPDLOG_LEVEL_DEBUG
                             ? MiniRtcLogDebug : MiniRtcLogInfo;
thread_local bool g_in_callback = false;
constexpr spdlog::level::level_enum kLevels[] = {
    spdlog::level::trace, spdlog::level::debug, spdlog::level::info,
    spdlog::level::warn, spdlog::level::err, spdlog::level::critical,
    spdlog::level::off};

class CallbackSink final : public spdlog::sinks::base_sink<std::mutex> {
 public:
  CallbackSink(MiniRtcOnLog callback, void* user_data)
      : callback_(callback), user_data_(user_data) {}
 private:
  void sink_it_(const spdlog::details::log_msg& message) override {
    const MiniRtcLogRecord record{
        static_cast<MiniRtcLogLevel>(message.level),
        std::chrono::duration_cast<std::chrono::microseconds>(
            message.time.time_since_epoch()).count(),
        message.source.filename, message.source.line,
        message.payload.data(), message.payload.size()};
    g_in_callback = true;
    try { callback_(&record, user_data_); } catch (...) {}
    g_in_callback = false;
  }
  void flush_() override {}
  MiniRtcOnLog callback_;
  void* user_data_;
};

std::string NormalizeLogDirectory(const std::string& log_dir) noexcept {
  try {
    const std::filesystem::path path = log_dir.empty() ? "logs" : log_dir;
    std::error_code ec;
    const auto absolute = std::filesystem::absolute(path, ec);
    return (ec ? path : absolute).lexically_normal().string();
  } catch (...) {
    try {
      return log_dir.empty() ? std::string("logs") : log_dir;
    } catch (...) {
      return {};
    }
  }
}

std::string MakeLogFilePath(const std::string& directory) noexcept {
  try {
    const std::filesystem::path dir_path =
        directory.empty() ? std::filesystem::path("logs")
                          : std::filesystem::path(directory);
    return (dir_path / "minirtc.log").string();
  } catch (...) {
    try {
      return directory.empty() ? std::string("logs/minirtc.log")
                               : directory + "/minirtc.log";
    } catch (...) {
      return {};
    }
  }
}

std::vector<spdlog::sink_ptr> Outputs(const std::string& directory,
                                      MiniRtcLogLevel level,
                                      MiniRtcOnLog callback,
                                      void* user_data,
                                      bool* file_sink_opened = nullptr) noexcept {
  if (file_sink_opened) *file_sink_opened = false;
  std::vector<spdlog::sink_ptr> sinks;
  try {
    if (level == MiniRtcLogOff) return sinks;
    if (callback) {
      sinks.push_back(std::make_shared<CallbackSink>(callback, user_data));
      return sinks;
    }
    try {
      sinks.push_back(std::make_shared<spdlog::sinks::stdout_color_sink_mt>());
    } catch (...) {
    }
    try {
      std::error_code ec;
      const std::filesystem::path dir_path =
          directory.empty() ? std::filesystem::path("logs")
                            : std::filesystem::path(directory);
      std::filesystem::create_directories(dir_path, ec);
      const std::string log_file = MakeLogFilePath(directory);
      if (!log_file.empty()) {
        sinks.push_back(
            std::make_shared<spdlog::sinks::rotating_file_sink_mt>(
                log_file, 5 * 1024 * 1024, 3));
        if (file_sink_opened) *file_sink_opened = true;
      }
    } catch (const spdlog::spdlog_ex&) {
      // Safely degrade to console-only (or empty) sinks when the directory
      // is read-only or inaccessible; never throw across logging boundaries.
    } catch (...) {
    }
  } catch (...) {
  }
  return sinks;
}

void RegisterLoggerLocked(const std::shared_ptr<spdlog::logger>& logger) noexcept {
  if (!logger) return;
  try {
    spdlog::drop(LOGGER_NAME);
    spdlog::register_logger(logger);
  } catch (...) {
  }
}

std::shared_ptr<spdlog::logger> CreateFallbackLogger() noexcept {
  try {
    auto logger = std::make_shared<spdlog::logger>(LOGGER_NAME);
    logger->set_level(spdlog::level::off);
    return logger;
  } catch (...) {
    return {};
  }
}

std::shared_ptr<spdlog::async_logger> BuildAsyncLogger(
    const std::shared_ptr<spdlog::sinks::dist_sink_mt>& output,
    const std::shared_ptr<spdlog::details::thread_pool>& pool,
    MiniRtcLogLevel level) {
  auto logger = std::make_shared<spdlog::async_logger>(
      LOGGER_NAME, output, pool,
      spdlog::async_overflow_policy::overrun_oldest);
  logger->set_level(kLevels[static_cast<size_t>(level)]);
  logger->flush_on(spdlog::level::info);
  return logger;
}

int ConfigureLogging(MiniRtcLogLevel level, MiniRtcOnLog callback, void* user_data) {
  if (level < MiniRtcLogTrace || level > MiniRtcLogOff) return -1;
  if (g_in_callback) return -2;
  std::lock_guard<std::mutex> configuration_lock(g_configuration_mutex);
  std::unique_lock<std::mutex> lock(g_logger_mutex);
  if (g_logger) {
    const auto old_output = g_output;
    const auto old_callback = g_callback;
    const auto directory = g_log_dir;
    if (!g_log_pool) {
      g_log_pool = std::make_shared<spdlog::details::thread_pool>(1024, 1);
    }
    const auto pool = g_log_pool;
    lock.unlock();
    // Build replacement logger outside g_logger_mutex; the outer configuration
    // lock serializes competing replacements.
    auto sinks = Outputs(directory, level, callback, user_data);
    auto new_output =
        std::make_shared<spdlog::sinks::dist_sink_mt>(sinks);
    auto new_logger = BuildAsyncLogger(new_output, pool, level);
    if (old_output && old_callback) {
      // Wait for any in-flight previous callback to finish before returning
      // so caller-owned user_data can be released safely, and redirect
      // already-queued records to the newly selected output.
      old_output->set_sinks(std::move(sinks));
    }
    RegisterLoggerLocked(new_logger);
    lock.lock();
    g_output = std::move(new_output);
    g_logger = std::move(new_logger);
  }
  g_level = level;
  g_callback = callback;
  g_callback_data = user_data;
  g_logger_configured = true;
  return 0;
}
}  // namespace

void InitLogger(const std::string& log_dir) {
  try {
    if (g_in_callback) return;
    const auto directory = NormalizeLogDirectory(log_dir);
    std::lock_guard<std::mutex> configuration_lock(g_configuration_mutex);
    std::unique_lock<std::mutex> lock(g_logger_mutex);
    if (g_log_dir_configured) {
      if (g_logger && directory != g_log_dir) {
        const auto logger = g_logger;
        const auto existing_dir = g_log_dir;
        lock.unlock();
        logger->warn(
            "InitLogger called after logger initialized. Keeping existing log "
            "directory");
        SPDLOG_LOGGER_DEBUG(logger, "Ignoring log directory {}, keeping {}",
                            directory, existing_dir);
      }
      return;
    }
    g_log_dir = directory;
    g_log_dir_configured = true;
    g_logger_configured = true;
    if (!g_logger || g_callback || g_level == MiniRtcLogOff) {
      return;
    }
    // Logger was previously default-initialized before any directory was
    // configured. Build a fresh logger for the explicit directory and swap
    // g_logger under g_logger_mutex without mutating existing sinks in place.
    const auto level = g_level;
    if (!g_log_pool) {
      g_log_pool = std::make_shared<spdlog::details::thread_pool>(1024, 1);
    }
    const auto pool = g_log_pool;
    lock.unlock();

    bool file_sink_opened = false;
    auto sinks = Outputs(directory, level, nullptr, nullptr, &file_sink_opened);
    auto new_output =
        std::make_shared<spdlog::sinks::dist_sink_mt>(std::move(sinks));
    auto new_logger = BuildAsyncLogger(new_output, pool, level);
    RegisterLoggerLocked(new_logger);

    lock.lock();
    g_output = std::move(new_output);
    g_logger = new_logger;
    lock.unlock();

    new_logger->info("Logger initialized");
    if (file_sink_opened) {
      SPDLOG_LOGGER_DEBUG(new_logger, "Log file: {}",
                          MakeLogFilePath(directory));
    } else {
      SPDLOG_LOGGER_DEBUG(
          new_logger,
          "Log file unavailable; continuing without file sink: {}",
          MakeLogFilePath(directory));
    }
  } catch (...) {
  }
}

std::shared_ptr<spdlog::logger> get_configured_logger() {
  try {
    {
      std::lock_guard<std::mutex> lock(g_logger_mutex);
      if (g_logger || !g_logger_configured) return g_logger;
    }
    return get_logger();
  } catch (...) {
    return {};
  }
}

std::shared_ptr<spdlog::logger> get_logger() {
  try {
    {
      std::lock_guard<std::mutex> lock(g_logger_mutex);
      if (g_logger) return g_logger;
    }
    std::lock_guard<std::mutex> configuration_lock(g_configuration_mutex);
    std::string directory;
    MiniRtcLogLevel level = MiniRtcLogInfo;
    MiniRtcOnLog callback = nullptr;
    void* callback_data = nullptr;
    std::shared_ptr<spdlog::details::thread_pool> pool;
    {
      std::lock_guard<std::mutex> lock(g_logger_mutex);
      if (g_logger) return g_logger;
      g_log_dir = NormalizeLogDirectory(g_log_dir);
      directory = g_log_dir;
      level = g_level;
      callback = g_callback;
      callback_data = g_callback_data;
      if (!g_log_pool) {
        g_log_pool = std::make_shared<spdlog::details::thread_pool>(1024, 1);
      }
      pool = g_log_pool;
    }
    bool file_sink_opened = false;
    auto sinks =
        Outputs(directory, level, callback, callback_data, &file_sink_opened);
    auto output =
        std::make_shared<spdlog::sinks::dist_sink_mt>(std::move(sinks));
    auto logger = BuildAsyncLogger(output, pool, level);
    RegisterLoggerLocked(logger);
    {
      std::lock_guard<std::mutex> lock(g_logger_mutex);
      g_output = std::move(output);
      g_logger = logger;
    }
    if (!callback && level != MiniRtcLogOff) {
      logger->info("Logger initialized");
      if (file_sink_opened) {
        SPDLOG_LOGGER_DEBUG(logger, "Log file: {}", MakeLogFilePath(directory));
      } else {
        SPDLOG_LOGGER_DEBUG(
            logger, "Log file unavailable; continuing without file sink: {}",
            MakeLogFilePath(directory));
      }
    }
    return logger;
  } catch (...) {
    try {
      std::lock_guard<std::mutex> lock(g_logger_mutex);
      if (g_logger) return g_logger;
    } catch (...) {
    }
    return CreateFallbackLogger();
  }
}
}  // namespace minirtc

int MiniRtcConfigureLogging(MiniRtcLogLevel level, MiniRtcOnLog callback,
                           void* user_data) {
  try { return minirtc::ConfigureLogging(level, callback, user_data); }
  catch (...) { return -3; }
}
