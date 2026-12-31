/**
 * @file web_ui_preference.h
 * @brief Isolated, host-wide Classic/V2 choice; never reloads the main config.
 */
#pragma once

#include <cctype>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "file_handler.h"

// Only the application-data directory accessor is needed by host().
// Avoid bringing platform/common.h (and its Boost/WinSock static
// initialization) into the isolated preference unit-test executable.
namespace platf {
  std::filesystem::path appdata();
}

namespace web_ui_preference {
  inline bool valid(const std::string_view choice) {
    return choice == "legacy" || choice == "v2";
  }

  inline std::string_view trim(std::string_view text) {
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) {
      text.remove_prefix(1);
    }
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) {
      text.remove_suffix(1);
    }
    return text;
  }

  // Recognize only the exact webui key, not a commented-out or similarly named key.
  inline bool is_setting_line(std::string_view line, bool first_line) {
    // Windows editors may prefix the file with a UTF-8 BOM. Ignore it only
    // for key recognition so the writer keeps the original bytes.
    if (first_line && line.starts_with("\xEF\xBB\xBF")) {
      line.remove_prefix(3);
    }
    const auto equal = line.find('=');
    return equal != std::string_view::npos && trim(line.substr(0, equal)) == "webui";
  }

  inline std::string parse_conf(const std::string_view content) {
    std::size_t offset = 0;
    while (offset < content.size()) {
      const auto end = content.find('\n', offset);
      const auto line = content.substr(offset, end == std::string_view::npos ? end : end - offset);
      if (is_setting_line(line, offset == 0)) {
        const auto value = line.substr(line.find('=') + 1);
        const auto parsed = trim(value.substr(0, value.find('#')));
        return valid(parsed) ? std::string(parsed) : "legacy";
      }
      if (end == std::string_view::npos) {
        break;
      }
      offset = end + 1;
    }
    return "legacy";
  }

  // Retain comments, other settings, whitespace and CRLF/LF line endings.
  // All repeated webui keys receive the same value so none can shadow another.
  inline std::string update_conf(const std::string_view original, const std::string_view choice) {
    if (original.empty()) {
      return "# Preferred Web UI for the system tray (legacy or v2).\nwebui = " + std::string(choice) + "\n";
    }
    std::string result;
    result.reserve(original.size() + choice.size() + 16);
    bool updated = false;
    std::size_t offset = 0;
    while (offset < original.size()) {
      const auto end = original.find('\n', offset);
      const auto line = original.substr(offset, end == std::string_view::npos ? end : end - offset);
      if (is_setting_line(line, offset == 0)) {
        const auto equal = line.find('=');
        auto value_start = equal + 1;
        while (value_start < line.size() && (line[value_start] == ' ' || line[value_start] == '\t')) {
          ++value_start;
        }
        const auto comment = line.find('#', value_start);
        auto value_end = comment == std::string_view::npos ? line.size() : comment;
        while (value_end > value_start && std::isspace(static_cast<unsigned char>(line[value_end - 1]))) {
          --value_end;
        }
        result.append(line.substr(0, value_start));
        result.append(choice);
        result.append(line.substr(value_end));
        updated = true;
      } else {
        result.append(line);
      }
      if (end == std::string_view::npos) {
        break;
      }
      result.push_back('\n');
      offset = end + 1;
    }
    if (!updated) {
      const auto last_lf = original.rfind('\n');
      const auto newline = last_lf != std::string_view::npos && last_lf > 0 && original[last_lf - 1] == '\r' ? "\r\n" : "\n";
      if (!result.empty() && result.back() != '\n') {
        result.append(newline);
      }
      result.append("webui = ");
      result.append(choice);
      result.append(newline);
    }
    return result;
  }

  // Read actual bytes (including CRLF), and distinguish a missing file
  // from an existing file that cannot be read.
  inline std::optional<std::string> read_conf_file(const std::filesystem::path &path) {
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(path, ec);
    if (status.type() == std::filesystem::file_type::not_found &&
        (!ec || ec == std::errc::no_such_file_or_directory)) {
      return std::string {};
    }
    if (ec || !std::filesystem::is_regular_file(path, ec)) {
      return std::nullopt;
    }
    const auto size = std::filesystem::file_size(path, ec);
    if (ec) {
      return std::nullopt;
    }
    // Read through the stream so I/O errors set badbit instead of escaping
    // the tray callback. Never replace a file after a short read.
    std::ifstream input(path, std::ios::binary);
    std::string content;
    char buffer[4096];
    while (input.read(buffer, sizeof(buffer)) || input.gcount()) {
      content.append(buffer, static_cast<std::size_t>(input.gcount()));
    }
    if (input.bad() || !input.eof() || content.size() != size) {
      return std::nullopt;
    }
    return content;
  }

  // The real host uses atomic file replacement via file_handler. Injected I/O
  // keeps the storage and concurrent tray/open contract testable.
  class store_t {
  public:
    using reader_t = std::function<std::optional<std::string>(const std::filesystem::path &)>;
    using writer_t = std::function<bool(const std::filesystem::path &, std::string_view)>;

    store_t(std::filesystem::path path, reader_t reader, writer_t writer):
        path_(std::move(path)),
        reader_(std::move(reader)),
        writer_(std::move(writer)) {}

    std::string read() const {
      std::lock_guard lock(mutex_);
      const auto content = reader_(path_);
      return content ? parse_conf(*content) : "legacy";
    }

    std::string tray_path() const {
      return read() == "v2" ? "/v2/" : "/";
    }

    bool write(const std::string_view choice) {
      if (!valid(choice)) {
        return false;
      }
      std::lock_guard lock(mutex_);
      const auto content = reader_(path_);
      return content && writer_(path_, update_conf(*content, choice));
    }

  private:
    std::filesystem::path path_;
    reader_t reader_;
    writer_t writer_;
    mutable std::mutex mutex_;
  };

  inline store_t make_host_store(const std::filesystem::path &directory, store_t::writer_t writer) {
    return {directory / "web-ui-preference.conf", read_conf_file, std::move(writer)};
  }

  inline store_t &host() {
    static auto store = make_host_store(platf::appdata(), [](const std::filesystem::path &path, std::string_view content) {
      return file_handler::write_file(path.string().c_str(), content) == 0;
    });
    return store;
  }
}  // namespace web_ui_preference
