/**
 * @file src/folder_sync.h
 * @brief Declarations for keeping a host folder in sync with a Moonlight client folder.
 */
#pragma once

// standard includes
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// local includes
#include "clipboard_sync.h"

namespace folder_sync {
  /// Name of the folder, directly under the sync root, that receives deleted files.
  inline constexpr std::string_view trash_folder_name = ".moonlight-sync-trash";
  /// Suffix of files that are still being received.
  inline constexpr std::string_view partial_suffix = ".moonlight-part";

  /**
   * @brief File in the synced folder.
   */
  struct sync_entry_t {
    std::string path;  ///< Forward-slash separated path relative to the sync root.
    std::uint64_t size = 0;  ///< Size in bytes.
    std::int64_t mtime_ms = 0;  ///< Last write time in milliseconds since the Unix epoch.
  };

  /**
   * @brief Check whether a file or folder name is excluded from syncing.
   *
   * @param name Single path component.
   * @return `true` for the trash folder, partial transfers and temporary or system files.
   */
  bool is_ignored_name(std::string_view name);

  /**
   * @brief List all synced files under a folder.
   *
   * @param root Sync root.
   * @return Files with paths relative to @p root, skipping ignored names and symbolic links.
   */
  std::vector<sync_entry_t> scan_folder(const std::filesystem::path &root);

  /**
   * @brief Resolve a client-provided relative path inside the sync root.
   *
   * @param root Sync root.
   * @param relative Forward-slash separated relative path.
   * @return Absolute path, or an empty optional when the path is unsafe, ignored or escapes the root.
   */
  std::optional<std::filesystem::path> resolve_in_root(const std::filesystem::path &root, std::string_view relative);

  /**
   * @brief Convert a file time to milliseconds since the Unix epoch.
   *
   * @param time File time.
   * @return Milliseconds since the Unix epoch.
   */
  std::int64_t to_unix_ms(std::filesystem::file_time_type time);

  /**
   * @brief Convert milliseconds since the Unix epoch to a file time.
   *
   * @param ms Milliseconds since the Unix epoch.
   * @return File time.
   */
  std::filesystem::file_time_type from_unix_ms(std::int64_t ms);

  /**
   * @brief Move a file into the trash folder of the sync root.
   *
   * @param root Sync root.
   * @param relative Forward-slash separated path of the file.
   * @return `true` when the file was moved or did not exist.
   */
  bool move_to_trash(const std::filesystem::path &root, std::string_view relative);

  /**
   * @brief List the files in the synced folder.
   *
   * @param response HTTP response object to populate.
   * @param request HTTP request data from the client.
   */
  void handle_list(clipboard_sync::resp_https_t response, clipboard_sync::req_https_t request);

  /**
   * @brief Return a byte range of a synced file.
   *
   * @param response HTTP response object to populate.
   * @param request HTTP request with `path`, `offset` and `length` arguments.
   */
  void handle_read(clipboard_sync::resp_https_t response, clipboard_sync::req_https_t request);

  /**
   * @brief Store one chunk of a file that is being received.
   *
   * @param response HTTP response object to populate.
   * @param request HTTP POST request with `path` and `offset` arguments and raw body.
   */
  void handle_write(clipboard_sync::resp_https_t response, clipboard_sync::req_https_t request);

  /**
   * @brief Replace a synced file with a fully received one.
   *
   * @param response HTTP response object to populate.
   * @param request HTTP request with `path`, `size` and `mtime` arguments.
   */
  void handle_commit(clipboard_sync::resp_https_t response, clipboard_sync::req_https_t request);

  /**
   * @brief Move a synced file to the trash folder.
   *
   * @param response HTTP response object to populate.
   * @param request HTTP request with the `path` argument.
   */
  void handle_delete(clipboard_sync::resp_https_t response, clipboard_sync::req_https_t request);

  /**
   * @brief Rename a synced file, used to keep both versions after a conflict.
   *
   * @param response HTTP response object to populate.
   * @param request HTTP request with `from` and `to` arguments.
   */
  void handle_rename(clipboard_sync::resp_https_t response, clipboard_sync::req_https_t request);
}  // namespace folder_sync
