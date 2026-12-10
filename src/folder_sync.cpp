/**
 * @file src/folder_sync.cpp
 * @brief Definitions for keeping a host folder in sync with a Moonlight client folder.
 */
// standard includes
#include <algorithm>
#include <array>
#include <chrono>
#include <ctime>
#include <fstream>
#include <functional>
#include <mutex>
#include <sstream>
#include <system_error>

// lib includes
#include <boost/property_tree/ptree.hpp>
#include <boost/property_tree/xml_parser.hpp>

// local includes
#include "config.h"
#include "folder_sync.h"
#include "logging.h"

namespace fs = std::filesystem;
namespace pt = boost::property_tree;

using namespace std::literals;

namespace folder_sync {
  namespace {
    constexpr std::uint64_t max_chunk_size = 8ULL * 1024 * 1024;  ///< Largest byte range served or accepted at once.

    std::mutex sync_mutex;  ///< Serializes all folder sync operations.

    /**
     * @brief Convert UTF-8 text to a filesystem path.
     *
     * @param utf8 UTF-8 encoded path.
     * @return Filesystem path.
     */
    fs::path path_from_utf8(std::string_view utf8) {
      return fs::path(std::u8string(reinterpret_cast<const char8_t *>(utf8.data()), utf8.size()));
    }

    /**
     * @brief Convert a filesystem path to UTF-8 using forward slashes.
     *
     * @param path Filesystem path.
     * @return UTF-8 encoded path.
     */
    std::string path_to_utf8(const fs::path &path) {
      const auto u8 = path.generic_u8string();
      return std::string(reinterpret_cast<const char *>(u8.data()), u8.size());
    }

    /**
     * @brief Lower-case ASCII letters for case-insensitive comparisons.
     *
     * @param text Input text.
     * @return Text with ASCII letters in lower case.
     */
    std::string ascii_lower(std::string_view text) {
      std::string out(text);
      std::ranges::transform(out, out.begin(), [](char c) {
        return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
      });
      return out;
    }

    /**
     * @brief Check that a path is inside a root, comparing case-insensitively on Windows.
     *
     * @param root Canonical root.
     * @param path Canonical path to check.
     * @return `true` when @p path is @p root or below it.
     */
    bool is_within(const fs::path &root, const fs::path &path) {
      auto r = root.begin();
      auto p = path.begin();
      for (; r != root.end(); ++r, ++p) {
        if (r->empty()) {
          continue;
        }
        if (p == path.end()) {
          return false;
        }
#ifdef _WIN32
        if (ascii_lower(path_to_utf8(*r)) != ascii_lower(path_to_utf8(*p))) {
          return false;
        }
#else
        if (*r != *p) {
          return false;
        }
#endif
      }
      return true;
    }

    /**
     * @brief Get the configured sync root, creating it when missing.
     *
     * @return Sync root, or an empty optional when folder sync is disabled or unusable.
     */
    std::optional<fs::path> sync_root() {
      if (config::sunshine.sync_folder.empty()) {
        return std::nullopt;
      }
      fs::path root = path_from_utf8(config::sunshine.sync_folder);
      if (root.is_relative()) {
        return std::nullopt;
      }
      std::error_code ec;
      fs::create_directories(root, ec);
      if (!fs::is_directory(root, ec)) {
        return std::nullopt;
      }
      return root;
    }

    /**
     * @brief Write an XML property tree as the response.
     *
     * @param response HTTP response object to populate.
     * @param tree Property tree to send.
     */
    void send_xml(const clipboard_sync::resp_https_t &response, const pt::ptree &tree) {
      std::ostringstream data;
      pt::write_xml(data, tree);
      response->write(data.str());
      response->close_connection_after_response = true;
    }

    /**
     * @brief Send an XML error response.
     *
     * @param response HTTP response object to populate.
     * @param status_code Status code to report.
     * @param message Human-readable message.
     */
    void send_error(const clipboard_sync::resp_https_t &response, int status_code, const std::string &message) {
      BOOST_LOG(warning) << "Folder sync: "sv << message;
      pt::ptree tree;
      tree.put("root.<xmlattr>.status_code", status_code);
      tree.put("root.<xmlattr>.status_message", message);
      send_xml(response, tree);
    }

    /**
     * @brief Send a successful XML response with optional file details.
     *
     * @param response HTTP response object to populate.
     * @param file File whose size and time to report, if any.
     */
    void send_ok(const clipboard_sync::resp_https_t &response, const std::optional<fs::path> &file = std::nullopt) {
      pt::ptree tree;
      tree.put("root.<xmlattr>.status_code", 200);
      if (file) {
        std::error_code ec;
        tree.put("root.size", fs::file_size(*file, ec));
        tree.put("root.mtime", to_unix_ms(fs::last_write_time(*file, ec)));
      }
      send_xml(response, tree);
    }

    /**
     * @brief Read a decimal query argument.
     *
     * @param args Parsed query arguments.
     * @param name Argument name.
     * @return Parsed value, or an empty optional when missing or malformed.
     */
    std::optional<std::int64_t> get_int(const SimpleWeb::CaseInsensitiveMultimap &args, const char *name) {
      auto it = args.find(name);
      if (it == args.end() || it->second.empty() || it->second.size() > 19) {
        return std::nullopt;
      }
      std::string_view text = it->second;
      bool negative = false;
      if (text.front() == '-') {
        negative = true;
        text.remove_prefix(1);
      }
      if (text.empty()) {
        return std::nullopt;
      }
      std::int64_t value = 0;
      for (char c : text) {
        if (c < '0' || c > '9') {
          return std::nullopt;
        }
        value = value * 10 + (c - '0');
      }
      return negative ? -value : value;
    }

    /**
     * @brief Decode a hex-encoded relative path argument and resolve it in the root.
     *
     * @param args Parsed query arguments.
     * @param name Argument name.
     * @param root Sync root.
     * @param relative Receives the decoded relative path.
     * @return Absolute path, or an empty optional when invalid.
     */
    std::optional<fs::path> get_path(const SimpleWeb::CaseInsensitiveMultimap &args, const char *name, const fs::path &root, std::string &relative) {
      auto it = args.find(name);
      if (it == args.end()) {
        return std::nullopt;
      }
      auto decoded = clipboard_sync::from_hex(it->second);
      if (!decoded) {
        return std::nullopt;
      }
      relative = std::move(*decoded);
      return resolve_in_root(root, relative);
    }

    /**
     * @brief Build a timestamped folder name for trashed files.
     *
     * @return Folder name derived from the local time.
     */
    std::string trash_batch_name() {
      const auto now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
      std::tm local {};
#ifdef _WIN32
      localtime_s(&local, &now);
#else
      localtime_r(&now, &local);
#endif
      std::array<char, 32> buffer {};
      std::strftime(buffer.data(), buffer.size(), "%Y%m%d-%H%M%S", &local);
      return buffer.data();
    }
  }  // namespace

  bool is_ignored_name(std::string_view name) {
    const auto lower = ascii_lower(name);
    return lower == trash_folder_name || lower.ends_with(partial_suffix) || lower.starts_with("~$") ||
           lower.starts_with(".~lock.") || lower == "thumbs.db" || lower == "desktop.ini" || lower == ".ds_store";
  }

  std::vector<sync_entry_t> scan_folder(const fs::path &root) {
    std::vector<sync_entry_t> entries;
    std::error_code ec;
    fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec);
    for (; !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
      std::error_code entry_ec;
      const auto name = path_to_utf8(it->path().filename());
      if (is_ignored_name(name) || it->is_symlink(entry_ec)) {
        if (it->is_directory(entry_ec) || it->is_symlink(entry_ec)) {
          it.disable_recursion_pending();
        }
        continue;
      }
      if (!it->is_regular_file(entry_ec)) {
        continue;
      }
      const auto relative = fs::relative(it->path(), root, entry_ec);
      const auto size = it->file_size(entry_ec);
      const auto mtime = it->last_write_time(entry_ec);
      if (entry_ec) {
        continue;
      }
      entries.push_back({path_to_utf8(relative), size, to_unix_ms(mtime)});
    }
    return entries;
  }

  std::optional<fs::path> resolve_in_root(const fs::path &root, std::string_view relative) {
    if (!clipboard_sync::is_safe_relative_path(relative)) {
      return std::nullopt;
    }
    for (std::size_t start = 0; start < relative.size();) {
      const auto end = std::min(relative.find('/', start), relative.size());
      if (is_ignored_name(relative.substr(start, end - start))) {
        return std::nullopt;
      }
      start = end + 1;
    }

    const auto target = root / path_from_utf8(relative);
    std::error_code ec;
    const auto canonical_root = fs::weakly_canonical(root, ec);
    if (ec) {
      return std::nullopt;
    }
    const auto canonical_target = fs::weakly_canonical(target, ec);
    if (ec || !is_within(canonical_root, canonical_target)) {
      return std::nullopt;
    }
    return target;
  }

  std::int64_t to_unix_ms(fs::file_time_type time) {
    const auto system = std::chrono::file_clock::to_sys(time);
    return std::chrono::duration_cast<std::chrono::milliseconds>(system.time_since_epoch()).count();
  }

  fs::file_time_type from_unix_ms(std::int64_t ms) {
    const std::chrono::sys_time<std::chrono::milliseconds> system {std::chrono::milliseconds {ms}};
    return std::chrono::time_point_cast<fs::file_time_type::duration>(std::chrono::file_clock::from_sys(system));
  }

  bool move_to_trash(const fs::path &root, std::string_view relative) {
    const auto source = resolve_in_root(root, relative);
    if (!source) {
      return false;
    }
    std::error_code ec;
    if (!fs::exists(*source, ec)) {
      return true;
    }
    const auto target = root / std::string(trash_folder_name) / trash_batch_name() / path_from_utf8(relative);
    fs::create_directories(target.parent_path(), ec);
    fs::rename(*source, target, ec);
    if (ec) {
      // A file with the same name may already be in this batch; keep both.
      fs::rename(*source, fs::path(target).concat("." + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())), ec);
    }
    return !ec;
  }

  void handle_list(clipboard_sync::resp_https_t response, clipboard_sync::req_https_t) {
    std::lock_guard lock {sync_mutex};
    const auto root = sync_root();
    if (!root) {
      send_error(response, 404, "Folder sync is disabled on the host");
      return;
    }

    pt::ptree tree;
    auto &node = tree.add_child("root", pt::ptree {});
    node.put("<xmlattr>.status_code", 200);
    node.put("root_id", std::to_string(std::hash<std::string> {}(ascii_lower(path_to_utf8(*root)))));
    node.put("now", to_unix_ms(fs::file_time_type::clock::now()));
    for (const auto &entry : scan_folder(*root)) {
      pt::ptree file;
      file.put("path", clipboard_sync::to_hex(entry.path));
      file.put("size", entry.size);
      file.put("mtime", entry.mtime_ms);
      node.push_back(std::make_pair("file", file));
    }
    send_xml(response, tree);
  }

  void handle_read(clipboard_sync::resp_https_t response, clipboard_sync::req_https_t request) {
    std::lock_guard lock {sync_mutex};
    const auto root = sync_root();
    const auto args = request->parse_query_string();
    std::string relative;
    const auto path = root ? get_path(args, "path", *root, relative) : std::nullopt;
    const auto offset = get_int(args, "offset");
    const auto length = get_int(args, "length");
    if (!path || !offset || !length || *offset < 0 || *length < 0 || static_cast<std::uint64_t>(*length) > max_chunk_size) {
      response->write(SimpleWeb::StatusCode::client_error_bad_request);
      response->close_connection_after_response = true;
      return;
    }

    std::ifstream in(*path, std::ios::binary);
    if (!in) {
      response->write(SimpleWeb::StatusCode::client_error_not_found);
      response->close_connection_after_response = true;
      return;
    }
    std::string data(static_cast<std::size_t>(*length), '\0');
    in.seekg(*offset);
    in.read(data.data(), *length);
    data.resize(static_cast<std::size_t>(std::max<std::streamsize>(in.gcount(), 0)));

    response->write(SimpleWeb::StatusCode::success_ok, data, {{"Content-Type", "application/octet-stream"}});
    response->close_connection_after_response = true;
  }

  void handle_write(clipboard_sync::resp_https_t response, clipboard_sync::req_https_t request) {
    std::lock_guard lock {sync_mutex};
    const auto root = sync_root();
    if (!root) {
      send_error(response, 404, "Folder sync is disabled on the host");
      return;
    }
    const auto args = request->parse_query_string();
    std::string relative;
    const auto path = get_path(args, "path", *root, relative);
    const auto offset = get_int(args, "offset");
    const auto body = request->content.string();
    if (!path || !offset || *offset < 0 || body.size() > max_chunk_size) {
      send_error(response, 400, "Invalid write request");
      return;
    }

    const auto partial = fs::path(*path).concat(std::string(partial_suffix));
    std::error_code ec;
    fs::create_directories(partial.parent_path(), ec);
    const auto current = fs::exists(partial, ec) ? fs::file_size(partial, ec) : 0;
    if (*offset != 0 && static_cast<std::uint64_t>(*offset) != current) {
      send_error(response, 400, "Unexpected chunk offset");
      return;
    }
    std::ofstream out(partial, std::ios::binary | (*offset == 0 ? std::ios::trunc : std::ios::app));
    out.write(body.data(), static_cast<std::streamsize>(body.size()));
    if (!out) {
      send_error(response, 500, "Unable to write " + relative);
      return;
    }
    send_ok(response);
  }

  void handle_commit(clipboard_sync::resp_https_t response, clipboard_sync::req_https_t request) {
    std::lock_guard lock {sync_mutex};
    const auto root = sync_root();
    if (!root) {
      send_error(response, 404, "Folder sync is disabled on the host");
      return;
    }
    const auto args = request->parse_query_string();
    std::string relative;
    const auto path = get_path(args, "path", *root, relative);
    const auto size = get_int(args, "size");
    const auto mtime = get_int(args, "mtime");
    if (!path || !size || !mtime) {
      send_error(response, 400, "Invalid commit request");
      return;
    }

    const auto partial = fs::path(*path).concat(std::string(partial_suffix));
    std::error_code ec;
    if (!fs::exists(partial, ec) || fs::file_size(partial, ec) != static_cast<std::uint64_t>(*size)) {
      send_error(response, 409, "Incomplete upload of " + relative);
      return;
    }
    if (fs::is_directory(*path, ec)) {
      send_error(response, 409, "A folder already uses the name " + relative);
      return;
    }
    fs::last_write_time(partial, from_unix_ms(*mtime), ec);
    fs::rename(partial, *path, ec);
    if (ec) {
      send_error(response, 500, "Unable to replace " + relative + ": " + ec.message());
      return;
    }
    send_ok(response, *path);
  }

  void handle_delete(clipboard_sync::resp_https_t response, clipboard_sync::req_https_t request) {
    std::lock_guard lock {sync_mutex};
    const auto root = sync_root();
    if (!root) {
      send_error(response, 404, "Folder sync is disabled on the host");
      return;
    }
    const auto args = request->parse_query_string();
    std::string relative;
    if (!get_path(args, "path", *root, relative)) {
      send_error(response, 400, "Invalid path");
      return;
    }
    if (!move_to_trash(*root, relative)) {
      send_error(response, 500, "Unable to move " + relative + " to the trash");
      return;
    }
    send_ok(response);
  }

  void handle_rename(clipboard_sync::resp_https_t response, clipboard_sync::req_https_t request) {
    std::lock_guard lock {sync_mutex};
    const auto root = sync_root();
    if (!root) {
      send_error(response, 404, "Folder sync is disabled on the host");
      return;
    }
    const auto args = request->parse_query_string();
    std::string from_relative;
    std::string to_relative;
    const auto from = get_path(args, "from", *root, from_relative);
    const auto to = get_path(args, "to", *root, to_relative);
    if (!from || !to) {
      send_error(response, 400, "Invalid path");
      return;
    }
    std::error_code ec;
    if (fs::exists(*to, ec)) {
      send_error(response, 409, to_relative + " already exists");
      return;
    }
    fs::create_directories(to->parent_path(), ec);
    fs::rename(*from, *to, ec);
    if (ec) {
      send_error(response, 500, "Unable to rename " + from_relative + ": " + ec.message());
      return;
    }
    send_ok(response, *to);
  }
}  // namespace folder_sync
