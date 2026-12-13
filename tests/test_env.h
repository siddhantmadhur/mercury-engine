// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Shared RAII test environment helpers: unique per-test/PID/counter temporary
// directories and environment variable guards that preserve unset vs empty.
#ifndef MERCURY_TESTS_TEST_ENV_H
#define MERCURY_TESTS_TEST_ENV_H

#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

#if __has_include(<gtest/gtest.h>)
#include <gtest/gtest.h>
#define MERCURY_TEST_ENV_HAS_GTEST 1
#endif

namespace Mercury::test {

namespace detail {

inline std::filesystem::path BaseTempDir() {
#ifdef MERCURY_TEST_ENV_HAS_GTEST
  const std::string gt_dir = ::testing::TempDir();
  if (!gt_dir.empty()) {
    return std::filesystem::path(gt_dir);
  }
#endif
  if (const char* test_tmpdir = std::getenv("TEST_TMPDIR");
      test_tmpdir && *test_tmpdir) {
    return std::filesystem::path(test_tmpdir);
  }
  return std::filesystem::temp_directory_path();
}

inline std::string SanitizeToken(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (unsigned char ch : text) {
    if (std::isalnum(ch) || ch == '-' || ch == '_') {
      out.push_back(static_cast<char>(ch));
    } else {
      out.push_back('_');
    }
  }
  return out;
}

inline std::string CurrentTestToken() {
#ifdef MERCURY_TEST_ENV_HAS_GTEST
  if (const auto* unit_test = ::testing::UnitTest::GetInstance()) {
    if (const auto* info = unit_test->current_test_info()) {
      return SanitizeToken(std::string(info->test_suite_name()) + "_" +
                           info->name());
    }
  }
#endif
  return {};
}

inline unsigned long long CurrentPid() {
#if defined(_WIN32)
  return static_cast<unsigned long long>(_getpid());
#else
  return static_cast<unsigned long long>(::getpid());
#endif
}

inline uint64_t NextTempCounter() {
  static std::atomic<uint64_t> counter{0};
  return counter.fetch_add(1, std::memory_order_relaxed);
}

}  // namespace detail

class ScopedTempDir {
 public:
  explicit ScopedTempDir(std::string_view prefix = "mercury_test") {
    const std::filesystem::path base = detail::BaseTempDir();
    const std::string clean_prefix = prefix.empty()
                                         ? std::string("mercury_test")
                                         : detail::SanitizeToken(prefix);
    const std::string test_token = detail::CurrentTestToken();
    const unsigned long long pid = detail::CurrentPid();

    std::error_code ec;
    std::filesystem::create_directories(base, ec);

    for (int attempt = 0; attempt < 1024; ++attempt) {
      std::string name = clean_prefix;
      if (!test_token.empty()) {
        name += "_" + test_token;
      }
      name += "_" + std::to_string(pid) + "_" +
              std::to_string(detail::NextTempCounter());
      std::filesystem::path candidate = base / name;
      ec.clear();
      if (std::filesystem::create_directories(candidate, ec) && !ec) {
        path_ = std::move(candidate);
        return;
      }
    }
    path_ = base / (clean_prefix + "_" + std::to_string(pid) + "_" +
                    std::to_string(detail::NextTempCounter()));
    std::filesystem::create_directories(path_, ec);
  }

  ~ScopedTempDir() { Cleanup(); }

  ScopedTempDir(const ScopedTempDir&) = delete;
  ScopedTempDir& operator=(const ScopedTempDir&) = delete;

  ScopedTempDir(ScopedTempDir&& other) noexcept
      : path_(std::move(other.path_)) {
    other.path_.clear();
  }

  ScopedTempDir& operator=(ScopedTempDir&& other) noexcept {
    if (this != &other) {
      Cleanup();
      path_ = std::move(other.path_);
      other.path_.clear();
    }
    return *this;
  }

  const std::filesystem::path& Path() const { return path_; }

 private:
  void Cleanup() {
    if (!path_.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(path_, ec);
      path_.clear();
    }
  }

  std::filesystem::path path_;
};

class ScopedEnvVar {
 public:
  ScopedEnvVar(std::string name, std::nullopt_t)
      : ScopedEnvVar(std::move(name), std::optional<std::string_view>{}) {}

  ScopedEnvVar(std::string name, const char* value)
      : ScopedEnvVar(
            std::move(name),
            value ? std::optional<std::string_view>(value) : std::nullopt) {}

  ScopedEnvVar(std::string name, std::string_view value)
      : ScopedEnvVar(std::move(name), std::optional<std::string_view>(value)) {}

  ScopedEnvVar(std::string name, const std::string& value)
      : ScopedEnvVar(std::move(name), std::optional<std::string_view>(value)) {}

  ScopedEnvVar(std::string name, const std::filesystem::path& value)
      : ScopedEnvVar(std::move(name), value.string()) {}

  ScopedEnvVar(std::string name, const std::optional<std::string>& value)
      : ScopedEnvVar(
            std::move(name),
            value ? std::optional<std::string_view>(*value) : std::nullopt) {}

  ~ScopedEnvVar() { Restore(); }

  ScopedEnvVar(const ScopedEnvVar&) = delete;
  ScopedEnvVar& operator=(const ScopedEnvVar&) = delete;

  ScopedEnvVar(ScopedEnvVar&& other) noexcept
      : name_(std::move(other.name_)),
        had_previous_(other.had_previous_),
        previous_(std::move(other.previous_)),
        active_(other.active_) {
    other.active_ = false;
  }

  ScopedEnvVar& operator=(ScopedEnvVar&& other) noexcept {
    if (this != &other) {
      Restore();
      name_ = std::move(other.name_);
      had_previous_ = other.had_previous_;
      previous_ = std::move(other.previous_);
      active_ = other.active_;
      other.active_ = false;
    }
    return *this;
  }

 private:
  ScopedEnvVar(std::string name, std::optional<std::string_view> value)
      : name_(std::move(name)) {
    if (const char* cur = std::getenv(name_.c_str())) {
      had_previous_ = true;
      previous_ = cur;
    }
    Set(value);
  }

  void Restore() {
    if (!active_) return;
    if (had_previous_) {
      Set(std::optional<std::string_view>(previous_));
    } else {
      Set(std::nullopt);
    }
    active_ = false;
  }

  void Set(std::optional<std::string_view> value) {
#if defined(_WIN32)
    _putenv_s(name_.c_str(), value ? std::string(*value).c_str() : "");
#else
    if (value) {
      setenv(name_.c_str(), std::string(*value).c_str(), 1);
    } else {
      unsetenv(name_.c_str());
    }
#endif
  }

  std::string name_;
  bool had_previous_ = false;
  std::string previous_;
  bool active_ = true;
};

}  // namespace Mercury::test

#endif  // MERCURY_TESTS_TEST_ENV_H
