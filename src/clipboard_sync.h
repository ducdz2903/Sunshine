/**
 * @file src/clipboard_sync.h
 * @brief Declarations for two-way clipboard and file transfer between Moonlight and the host.
 */
#pragma once

// standard includes
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// lib includes
#include <Simple-Web-Server/server_http.hpp>

// local includes
#include "nvhttp.h"

namespace clipboard_sync {
  /**
   * @brief Snapshot of the host clipboard contents in transport-friendly form.
   */
  struct clipboard_content_t {
    std::optional<std::string> text;  ///< UTF-8 text, when the clipboard holds text.
    std::optional<std::string> image;  ///< Encoded image file (BMP or PNG), when the clipboard holds an image.
    std::string image_type;  ///< MIME type of @ref image, either `image/bmp` or `image/png`.
    std::vector<std::filesystem::path> files;  ///< Absolute paths of copied files or folders.
  };

  /**
   * @brief Kind of an entry that can be downloaded from a clipboard snapshot.
   */
  enum class entry_kind_e {
    image,  ///< In-memory image data.
    file,  ///< Regular file on disk.
    directory  ///< Directory that must be created by the client.
  };

  /**
   * @brief Downloadable entry of a clipboard snapshot.
   */
  struct download_entry_t {
    entry_kind_e kind;  ///< Type of the entry.
    std::string relative_path;  ///< Forward-slash separated path relative to the transfer root.
    std::filesystem::path source;  ///< Absolute source path for files.
    std::uint64_t size = 0;  ///< Size in bytes.
  };

  /**
   * @brief Encode bytes as lowercase hexadecimal.
   *
   * @param data Bytes to encode.
   * @return Hexadecimal string.
   */
  std::string to_hex(std::string_view data);

  /**
   * @brief Decode a hexadecimal string.
   *
   * @param hex Hexadecimal input, upper or lower case.
   * @return Decoded bytes, or an empty optional when the input is malformed.
   */
  std::optional<std::string> from_hex(std::string_view hex);

  /**
   * @brief Check that a client-provided relative path is safe to create under a transfer root.
   *
   * @param path Forward-slash separated relative path.
   * @return `true` when the path has no empty, `.` or `..` components and no reserved characters.
   */
  bool is_safe_relative_path(std::string_view path);

  /**
   * @brief Build a BMP file from a packed device independent bitmap.
   *
   * @param dib Packed DIB (BITMAPINFOHEADER-family header, optional masks and palette, then pixels).
   * @return BMP file bytes, or an empty optional when the DIB header is invalid.
   */
  std::optional<std::string> bmp_from_dib(std::string_view dib);

  /**
   * @brief Extract the packed device independent bitmap from a BMP file.
   *
   * @param bmp BMP file bytes.
   * @return Packed DIB bytes, or an empty optional when the input is not a BMP file.
   */
  std::optional<std::string> dib_from_bmp(std::string_view bmp);

  /**
   * @brief List all downloadable entries for a set of copied files and folders.
   *
   * @param paths Absolute paths of copied items.
   * @return Entries with relative paths rooted at each item's file name.
   */
  std::vector<download_entry_t> enumerate_entries(const std::vector<std::filesystem::path> &paths);

  /**
   * @brief Build a unique folder name for an incoming transfer.
   *
   * @return Folder name derived from the local time.
   */
  std::string make_transfer_folder_name();

  namespace platform {
    /**
     * @brief Read the host clipboard.
     *
     * @return Clipboard contents, or an empty optional when the clipboard can't be read.
     */
    std::optional<clipboard_content_t> read_clipboard();

    /**
     * @brief Replace the host clipboard contents.
     *
     * @param text UTF-8 text to place on the clipboard, if any.
     * @param dib Packed DIB image to place on the clipboard, if any.
     * @param files Absolute paths of files or folders to place on the clipboard.
     * @return `true` on success.
     */
    bool write_clipboard(const std::optional<std::string> &text, const std::optional<std::string> &dib, const std::vector<std::filesystem::path> &files);

    /**
     * @brief Get the folder where received files are stored.
     *
     * @return Base folder for incoming transfers.
     */
    std::filesystem::path incoming_root();
  }  // namespace platform

  /// Shared pointer to an HTTPS response.
  using resp_https_t = std::shared_ptr<typename SimpleWeb::ServerBase<nvhttp::SunshineHTTPS>::Response>;
  /// Shared pointer to an HTTPS request.
  using req_https_t = std::shared_ptr<typename SimpleWeb::ServerBase<nvhttp::SunshineHTTPS>::Request>;

  /**
   * @brief Return the host clipboard as XML and remember downloadable entries.
   *
   * @param response HTTP response object to populate.
   * @param request HTTP request data from the client.
   */
  void handle_get(resp_https_t response, req_https_t request);

  /**
   * @brief Return a byte range of one entry from a clipboard snapshot.
   *
   * @param response HTTP response object to populate.
   * @param request HTTP request with `id`, `index`, `offset` and `length` arguments.
   */
  void handle_fetch(resp_https_t response, req_https_t request);

  /**
   * @brief Start an upload that will replace the host clipboard.
   *
   * @param response HTTP response object to populate.
   * @param request HTTP request data from the client.
   */
  void handle_upload_begin(resp_https_t response, req_https_t request);

  /**
   * @brief Store one chunk of an upload.
   *
   * @param response HTTP response object to populate.
   * @param request HTTP POST request with `id`, `kind`, `path`, `offset` arguments and raw body.
   */
  void handle_upload_chunk(resp_https_t response, req_https_t request);

  /**
   * @brief Finish an upload and place its contents on the host clipboard.
   *
   * @param response HTTP response object to populate.
   * @param request HTTP request with the upload `id`.
   */
  void handle_upload_finish(resp_https_t response, req_https_t request);
}  // namespace clipboard_sync
