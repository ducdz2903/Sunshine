/**
 * @file src/clipboard_sync.cpp
 * @brief Definitions for two-way clipboard and file transfer between Moonlight and the host.
 */
// standard includes
#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <ctime>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <system_error>
#include <thread>

// lib includes
#include <boost/property_tree/ptree.hpp>
#include <boost/property_tree/xml_parser.hpp>

// local includes
#include "clipboard_sync.h"
#include "logging.h"
#include "utility.h"
#include "uuid.h"

#ifdef _WIN32
  // platform includes
  #include "platform/windows/misc.h"
  #include "platform/windows/utf_utils.h"

  #include <shellapi.h>
  #include <shlobj.h>

  // rpcdce.h defines uuid_t as a macro, which would break uuid_util::uuid_t.
  #ifdef uuid_t
    #undef uuid_t
  #endif
#endif

namespace fs = std::filesystem;
namespace pt = boost::property_tree;

using namespace std::literals;

namespace clipboard_sync {
  namespace {
    constexpr std::uint64_t max_chunk_size = 8ULL * 1024 * 1024;  ///< Largest byte range served or accepted at once.
    constexpr std::size_t max_memory_payload = 512ULL * 1024 * 1024;  ///< Largest in-memory text or image payload.
    constexpr auto session_lifetime = 2h;  ///< How long snapshots and uploads are kept.
    constexpr std::size_t max_sessions = 8;  ///< Largest number of snapshots or uploads kept at once.

    /**
     * @brief Remembered clipboard snapshot that a client can download from.
     */
    struct snapshot_t {
      std::vector<download_entry_t> entries;  ///< Downloadable entries.
      std::string image;  ///< Image bytes for the image entry.
      std::chrono::steady_clock::time_point created;  ///< Creation time.
    };

    /**
     * @brief Upload in progress from a client.
     */
    struct upload_t {
      std::optional<std::string> text;  ///< Received text.
      std::optional<std::string> image;  ///< Received BMP image.
      fs::path root;  ///< Folder that receives files, created on first use.
      std::vector<std::string> top_level;  ///< Top-level names that will be placed on the clipboard.
      std::chrono::steady_clock::time_point created;  ///< Creation time.
    };

    std::mutex state_mutex;  ///< Protects @ref snapshots and @ref uploads.
    std::map<std::string, snapshot_t> snapshots;  ///< Snapshots by ID.
    std::map<std::string, upload_t> uploads;  ///< Uploads by ID.

    /**
     * @brief Remove expired sessions and keep the map below its size limit.
     *
     * @param sessions Session map to prune.
     */
    template<class T>
    void prune(std::map<std::string, T> &sessions) {
      const auto now = std::chrono::steady_clock::now();
      std::erase_if(sessions, [&now](const auto &item) {
        return now - item.second.created > session_lifetime;
      });
      while (sessions.size() >= max_sessions) {
        auto oldest = std::min_element(sessions.begin(), sessions.end(), [](const auto &a, const auto &b) {
          return a.second.created < b.second.created;
        });
        sessions.erase(oldest);
      }
    }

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
     * @brief Read a little-endian unsigned integer.
     *
     * @param data Source bytes.
     * @param offset Byte offset of the value.
     * @param size Number of bytes, up to 4.
     * @return Decoded value.
     */
    std::uint32_t read_le(std::string_view data, std::size_t offset, std::size_t size) {
      std::uint32_t value = 0;
      for (std::size_t i = 0; i < size; ++i) {
        value |= static_cast<std::uint32_t>(static_cast<unsigned char>(data[offset + i])) << (8 * i);
      }
      return value;
    }

    /**
     * @brief Append a little-endian 32-bit integer.
     *
     * @param out Destination string.
     * @param value Value to append.
     */
    void append_le32(std::string &out, std::uint32_t value) {
      for (int i = 0; i < 4; ++i) {
        out.push_back(static_cast<char>((value >> (8 * i)) & 0xFF));
      }
    }

    /**
     * @brief Compute the size of the DIB header, masks and palette.
     *
     * @param dib Packed DIB bytes.
     * @return Offset of the pixel data within the DIB, or an empty optional when invalid.
     */
    std::optional<std::size_t> dib_pixel_offset(std::string_view dib) {
      if (dib.size() < 40) {
        return std::nullopt;
      }
      const std::size_t header_size = read_le(dib, 0, 4);
      if (header_size < 40 || header_size > dib.size()) {
        return std::nullopt;
      }
      const auto bit_count = read_le(dib, 14, 2);
      const auto compression = read_le(dib, 16, 4);
      const auto colors_used = read_le(dib, 32, 4);

      std::size_t masks = 0;
      if (header_size == 40) {
        if (compression == 3) {  // BI_BITFIELDS
          masks = 12;
        }
        else if (compression == 6) {  // BI_ALPHABITFIELDS
          masks = 16;
        }
      }

      std::size_t palette = colors_used;
      if (palette == 0 && bit_count <= 8) {
        palette = std::size_t {1} << bit_count;
      }
      if (palette > 256) {
        return std::nullopt;
      }

      const auto offset = header_size + masks + palette * 4;
      if (offset > dib.size()) {
        return std::nullopt;
      }
      return offset;
    }

    /**
     * @brief Write an XML property tree as the response.
     *
     * @param response HTTP response object to populate.
     * @param tree Property tree to send.
     */
    void send_xml(const resp_https_t &response, const pt::ptree &tree) {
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
    void send_error(const resp_https_t &response, int status_code, const std::string &message) {
      BOOST_LOG(warning) << "Clipboard sync: "sv << message;
      pt::ptree tree;
      tree.put("root.<xmlattr>.status_code", status_code);
      tree.put("root.<xmlattr>.status_message", message);
      send_xml(response, tree);
    }

    /**
     * @brief Read an unsigned integer query argument.
     *
     * @param args Parsed query arguments.
     * @param name Argument name.
     * @return Parsed value, or an empty optional when missing or malformed.
     */
    std::optional<std::uint64_t> get_uint(const SimpleWeb::CaseInsensitiveMultimap &args, const char *name) {
      auto it = args.find(name);
      if (it == args.end() || it->second.empty() || it->second.size() > 19) {
        return std::nullopt;
      }
      std::uint64_t value = 0;
      for (char c : it->second) {
        if (c < '0' || c > '9') {
          return std::nullopt;
        }
        value = value * 10 + static_cast<std::uint64_t>(c - '0');
      }
      return value;
    }

    /**
     * @brief Read a string query argument.
     *
     * @param args Parsed query arguments.
     * @param name Argument name.
     * @return Argument value, or an empty string when missing.
     */
    std::string get_string(const SimpleWeb::CaseInsensitiveMultimap &args, const char *name) {
      auto it = args.find(name);
      return it == args.end() ? std::string {} : it->second;
    }

    /**
     * @brief Check whether a path component is a reserved Windows device name.
     *
     * @param component Single path component.
     * @return `true` for names such as `CON`, `NUL`, `COM1` or `lpt9.txt`.
     */
    bool is_reserved_device_name(std::string_view component) {
      auto stem = component.substr(0, component.find('.'));
      std::string upper;
      for (char c : stem) {
        upper.push_back((c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : c);
      }
      if (upper == "CON" || upper == "PRN" || upper == "AUX" || upper == "NUL" || upper == "CONIN$" || upper == "CONOUT$") {
        return true;
      }
      return upper.size() == 4 && (upper.starts_with("COM") || upper.starts_with("LPT")) && upper[3] >= '0' && upper[3] <= '9';
    }

    /**
     * @brief Get the first component of a relative path.
     *
     * @param path Forward-slash separated relative path.
     * @return Top-level component.
     */
    std::string top_level_of(std::string_view path) {
      return std::string(path.substr(0, path.find('/')));
    }
  }  // namespace

  std::string to_hex(std::string_view data) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string out;
    out.reserve(data.size() * 2);
    for (unsigned char c : data) {
      out.push_back(digits[c >> 4]);
      out.push_back(digits[c & 0xF]);
    }
    return out;
  }

  std::optional<std::string> from_hex(std::string_view hex) {
    if (hex.size() % 2 != 0) {
      return std::nullopt;
    }
    auto nibble = [](char c) -> int {
      if (c >= '0' && c <= '9') {
        return c - '0';
      }
      if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
      }
      if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
      }
      return -1;
    };
    std::string out;
    out.reserve(hex.size() / 2);
    for (std::size_t i = 0; i < hex.size(); i += 2) {
      const int high = nibble(hex[i]);
      const int low = nibble(hex[i + 1]);
      if (high < 0 || low < 0) {
        return std::nullopt;
      }
      out.push_back(static_cast<char>((high << 4) | low));
    }
    return out;
  }

  bool is_safe_relative_path(std::string_view path) {
    if (path.empty() || path.size() > 4096) {
      return false;
    }
    std::size_t start = 0;
    while (start <= path.size()) {
      const auto end = std::min(path.find('/', start), path.size());
      const auto component = path.substr(start, end - start);
      if (component.empty() || component == "." || component == ".." || component.size() > 255) {
        return false;
      }
      for (unsigned char c : component) {
        if (c < 0x20 || std::string_view("\\:*?\"<>|").find(static_cast<char>(c)) != std::string_view::npos) {
          return false;
        }
      }
      // Windows silently strips trailing dots and spaces, which could alias other names.
      if (component.back() == '.' || component.back() == ' ') {
        return false;
      }
      if (is_reserved_device_name(component)) {
        return false;
      }
      start = end + 1;
    }
    return true;
  }

  std::optional<std::string> bmp_from_dib(std::string_view dib) {
    const auto pixel_offset = dib_pixel_offset(dib);
    if (!pixel_offset) {
      return std::nullopt;
    }
    std::string bmp;
    bmp.reserve(dib.size() + 14);
    bmp.append("BM");
    append_le32(bmp, static_cast<std::uint32_t>(dib.size() + 14));
    append_le32(bmp, 0);
    append_le32(bmp, static_cast<std::uint32_t>(*pixel_offset + 14));
    bmp.append(dib);
    return bmp;
  }

  std::optional<std::string> dib_from_bmp(std::string_view bmp) {
    if (bmp.size() < 14 + 40 || bmp.substr(0, 2) != "BM") {
      return std::nullopt;
    }
    const std::size_t declared_offset = read_le(bmp, 10, 4);
    const auto dib = bmp.substr(14);
    const auto pixel_offset = dib_pixel_offset(dib);
    if (!pixel_offset || declared_offset < *pixel_offset + 14 || declared_offset > bmp.size()) {
      return std::nullopt;
    }
    // Drop any gap between the palette and the pixel data, since a packed DIB has none.
    std::string out(dib.substr(0, *pixel_offset));
    out.append(bmp.substr(declared_offset));
    return out;
  }

  std::vector<download_entry_t> enumerate_entries(const std::vector<fs::path> &paths) {
    std::vector<download_entry_t> entries;
    for (const auto &path : paths) {
      std::error_code ec;
      const auto name = path_to_utf8(path.filename());
      if (name.empty()) {
        continue;
      }
      const auto status = fs::status(path, ec);
      if (ec) {
        continue;
      }
      if (fs::is_regular_file(status)) {
        const auto size = fs::file_size(path, ec);
        entries.push_back({entry_kind_e::file, name, path, ec ? 0 : size});
        continue;
      }
      if (!fs::is_directory(status)) {
        continue;
      }
      entries.push_back({entry_kind_e::directory, name, path, 0});
      fs::recursive_directory_iterator it(path, fs::directory_options::skip_permission_denied, ec);
      for (; !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        std::error_code entry_ec;
        const auto relative = name + "/" + path_to_utf8(fs::relative(it->path(), path, entry_ec));
        if (entry_ec) {
          continue;
        }
        if (it->is_symlink(entry_ec)) {
          it.disable_recursion_pending();
          continue;
        }
        if (it->is_directory(entry_ec)) {
          entries.push_back({entry_kind_e::directory, relative, it->path(), 0});
        }
        else if (it->is_regular_file(entry_ec)) {
          const auto size = it->file_size(entry_ec);
          entries.push_back({entry_kind_e::file, relative, it->path(), entry_ec ? 0 : size});
        }
      }
    }
    return entries;
  }

  std::string make_transfer_folder_name() {
    const auto now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm local {};
#ifdef _WIN32
    localtime_s(&local, &now);
#else
    localtime_r(&now, &local);
#endif
    std::array<char, 32> buffer {};
    std::strftime(buffer.data(), buffer.size(), "%Y%m%d-%H%M%S", &local);
    return std::string(buffer.data()) + "-" + uuid_util::uuid_t::generate().string().substr(0, 4);
  }

#ifdef _WIN32
  namespace platform {
    namespace {
      /**
       * @brief Run a function on a fresh thread attached to the input desktop.
       *
       * @param fn Function to run.
       * @return Result of @p fn.
       */
      template<class F>
      auto run_on_input_desktop(F &&fn) -> decltype(fn()) {
        decltype(fn()) result {};
        std::thread worker([&]() {
          platf::syncThreadDesktop();
          result = fn();
        });
        worker.join();
        return result;
      }

      /**
       * @brief Open the clipboard, retrying while another process holds it.
       *
       * @param owner Window that will own the clipboard, or null.
       * @return `true` when the clipboard was opened.
       */
      bool open_clipboard(HWND owner) {
        for (int attempt = 0; attempt < 20; ++attempt) {
          if (OpenClipboard(owner)) {
            return true;
          }
          Sleep(25);
        }
        BOOST_LOG(warning) << "Clipboard sync: unable to open the clipboard: "sv << GetLastError();
        return false;
      }

      /**
       * @brief Copy a clipboard global memory handle into a string.
       *
       * @param handle Global memory handle.
       * @return Copied bytes.
       */
      std::optional<std::string> copy_global(HANDLE handle) {
        if (!handle) {
          return std::nullopt;
        }
        const auto size = GlobalSize(handle);
        auto *data = static_cast<const char *>(GlobalLock(handle));
        if (!data) {
          return std::nullopt;
        }
        std::string out(data, size);
        GlobalUnlock(handle);
        return out;
      }

      /**
       * @brief Place bytes on the open clipboard.
       *
       * @param format Clipboard format.
       * @param data Bytes to place.
       * @return `true` on success.
       */
      bool set_global(UINT format, std::string_view data) {
        HGLOBAL handle = GlobalAlloc(GMEM_MOVEABLE, data.size());
        if (!handle) {
          return false;
        }
        auto *dest = static_cast<char *>(GlobalLock(handle));
        if (!dest) {
          GlobalFree(handle);
          return false;
        }
        std::memcpy(dest, data.data(), data.size());
        GlobalUnlock(handle);
        if (!SetClipboardData(format, handle)) {
          GlobalFree(handle);
          return false;
        }
        return true;
      }
    }  // namespace

    std::optional<clipboard_content_t> read_clipboard() {
      return run_on_input_desktop([]() -> std::optional<clipboard_content_t> {
        if (!open_clipboard(nullptr)) {
          return std::nullopt;
        }
        auto close = util::fail_guard([]() {
          CloseClipboard();
        });

        clipboard_content_t content;
        if (IsClipboardFormatAvailable(CF_HDROP)) {
          if (auto drop = static_cast<HDROP>(GetClipboardData(CF_HDROP))) {
            const UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
            for (UINT i = 0; i < count; ++i) {
              const UINT length = DragQueryFileW(drop, i, nullptr, 0);
              std::wstring name(length, L'\0');
              DragQueryFileW(drop, i, name.data(), length + 1);
              content.files.emplace_back(name);
            }
          }
          if (!content.files.empty()) {
            return content;
          }
        }

        if (IsClipboardFormatAvailable(CF_UNICODETEXT)) {
          if (auto handle = GetClipboardData(CF_UNICODETEXT)) {
            if (auto *text = static_cast<const wchar_t *>(GlobalLock(handle))) {
              const auto max_chars = GlobalSize(handle) / sizeof(wchar_t);
              content.text = utf_utils::to_utf8(std::wstring(text, wcsnlen(text, max_chars)));
              GlobalUnlock(handle);
            }
          }
        }

        const UINT png_format = RegisterClipboardFormatW(L"PNG");
        if (png_format && IsClipboardFormatAvailable(png_format)) {
          if (auto png = copy_global(GetClipboardData(png_format)); png && !png->empty()) {
            content.image = std::move(png);
            content.image_type = "image/png";
          }
        }
        if (!content.image && IsClipboardFormatAvailable(CF_DIB)) {
          if (auto dib = copy_global(GetClipboardData(CF_DIB))) {
            if (auto bmp = bmp_from_dib(*dib)) {
              content.image = std::move(bmp);
              content.image_type = "image/bmp";
            }
          }
        }
        return content;
      });
    }

    bool write_clipboard(const std::optional<std::string> &text, const std::optional<std::string> &dib, const std::vector<fs::path> &files) {
      return run_on_input_desktop([&]() -> bool {
        // SetClipboardData() needs a clipboard owner window. Data placed with
        // GMEM_MOVEABLE stays on the clipboard after this window is destroyed.
        HWND owner = CreateWindowExW(0, L"STATIC", L"Sunshine clipboard", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
        auto destroy = util::fail_guard([owner]() {
          if (owner) {
            DestroyWindow(owner);
          }
        });
        if (!open_clipboard(owner)) {
          return false;
        }
        auto close = util::fail_guard([]() {
          CloseClipboard();
        });
        EmptyClipboard();

        bool ok = true;
        if (text) {
          const auto wide = utf_utils::from_utf8(*text);
          ok &= set_global(CF_UNICODETEXT, std::string_view(reinterpret_cast<const char *>(wide.c_str()), (wide.size() + 1) * sizeof(wchar_t)));
        }
        if (dib) {
          ok &= set_global(CF_DIB, *dib);
        }
        if (!files.empty()) {
          std::wstring list;
          for (const auto &file : files) {
            list += file.wstring();
            list.push_back(L'\0');
          }
          list.push_back(L'\0');

          DROPFILES header {};
          header.pFiles = sizeof(DROPFILES);
          header.fWide = TRUE;
          std::string data(reinterpret_cast<const char *>(&header), sizeof(header));
          data.append(reinterpret_cast<const char *>(list.data()), list.size() * sizeof(wchar_t));
          ok &= set_global(CF_HDROP, data);

          const UINT effect_format = RegisterClipboardFormatW(L"Preferred DropEffect");
          const DWORD effect = DROPEFFECT_COPY;
          if (effect_format) {
            set_global(effect_format, std::string_view(reinterpret_cast<const char *>(&effect), sizeof(effect)));
          }
        }
        return ok;
      });
    }

    fs::path incoming_root() {
      // FOLDERID_Downloads, defined locally to avoid depending on libuuid.
      static const GUID downloads_folder = {0x374DE290, 0x123F, 0x4565, {0x91, 0x64, 0x39, 0xC4, 0x92, 0x5E, 0x46, 0x7B}};

      HANDLE user_token = platf::is_running_as_system() ? platf::retrieve_users_token(false) : nullptr;
      auto close_token = util::fail_guard([user_token]() {
        if (user_token) {
          CloseHandle(user_token);
        }
      });

      fs::path base;
      PWSTR folder = nullptr;
      if (SUCCEEDED(SHGetKnownFolderPath(downloads_folder, 0, user_token, &folder)) && folder) {
        base = folder;
      }
      if (folder) {
        CoTaskMemFree(folder);
      }
      if (base.empty()) {
        std::error_code ec;
        base = fs::temp_directory_path(ec);
      }
      return base / L"Moonlight Clipboard";
    }
  }  // namespace platform
#else
  namespace platform {
    std::optional<clipboard_content_t> read_clipboard() {
      return std::nullopt;
    }

    bool write_clipboard(const std::optional<std::string> &, const std::optional<std::string> &, const std::vector<fs::path> &) {
      return false;
    }

    fs::path incoming_root() {
      std::error_code ec;
      return fs::temp_directory_path(ec) / "Moonlight Clipboard";
    }
  }  // namespace platform
#endif

  void handle_get(resp_https_t response, req_https_t) {
    auto content = platform::read_clipboard();
    if (!content) {
      send_error(response, 500, "Unable to read the host clipboard");
      return;
    }

    snapshot_t snapshot;
    snapshot.created = std::chrono::steady_clock::now();
    snapshot.entries = enumerate_entries(content->files);
    std::string image_type;
    if (content->image && content->image->size() <= max_memory_payload) {
      download_entry_t image_entry {entry_kind_e::image, {}, {}, content->image->size()};
      snapshot.entries.insert(snapshot.entries.begin(), std::move(image_entry));
      snapshot.image = std::move(*content->image);
      image_type = content->image_type;
    }

    pt::ptree tree;
    auto &root = tree.add_child("root", pt::ptree {});
    root.put("<xmlattr>.status_code", 200);

    const auto id = uuid_util::uuid_t::generate().string();
    root.put("id", id);
    if (content->text && content->text->size() <= max_memory_payload) {
      root.put("text", to_hex(*content->text));
    }
    for (std::size_t i = 0; i < snapshot.entries.size(); ++i) {
      const auto &entry = snapshot.entries[i];
      pt::ptree node;
      node.put("index", i);
      node.put("kind", entry.kind == entry_kind_e::image ? "image" : entry.kind == entry_kind_e::file ? "file" :
                                                                                                         "dir");
      node.put("path", to_hex(entry.relative_path));
      node.put("size", entry.size);
      if (entry.kind == entry_kind_e::image) {
        node.put("type", image_type);
      }
      root.push_back(std::make_pair("entry", node));
    }

    {
      std::lock_guard lock {state_mutex};
      prune(snapshots);
      snapshots.emplace(id, std::move(snapshot));
    }
    send_xml(response, tree);
  }

  void handle_fetch(resp_https_t response, req_https_t request) {
    const auto args = request->parse_query_string();
    const auto id = get_string(args, "id");
    const auto index = get_uint(args, "index");
    const auto offset = get_uint(args, "offset");
    const auto length = get_uint(args, "length");
    if (!index || !offset || !length || *length > max_chunk_size) {
      response->write(SimpleWeb::StatusCode::client_error_bad_request);
      response->close_connection_after_response = true;
      return;
    }

    std::string data;
    {
      std::lock_guard lock {state_mutex};
      auto it = snapshots.find(id);
      if (it == snapshots.end() || *index >= it->second.entries.size()) {
        response->write(SimpleWeb::StatusCode::client_error_not_found);
        response->close_connection_after_response = true;
        return;
      }
      const auto &entry = it->second.entries[*index];
      if (entry.kind == entry_kind_e::image) {
        if (*offset < it->second.image.size()) {
          data = it->second.image.substr(*offset, *length);
        }
      }
      else if (entry.kind == entry_kind_e::file) {
        std::ifstream in(entry.source, std::ios::binary);
        if (!in) {
          response->write(SimpleWeb::StatusCode::server_error_internal_server_error);
          response->close_connection_after_response = true;
          return;
        }
        in.seekg(static_cast<std::streamoff>(*offset));
        data.resize(*length);
        in.read(data.data(), static_cast<std::streamsize>(*length));
        data.resize(static_cast<std::size_t>(std::max<std::streamsize>(in.gcount(), 0)));
      }
    }

    response->write(SimpleWeb::StatusCode::success_ok, data, {{"Content-Type", "application/octet-stream"}});
    response->close_connection_after_response = true;
  }

  void handle_upload_begin(resp_https_t response, req_https_t) {
    const auto id = uuid_util::uuid_t::generate().string();
    {
      std::lock_guard lock {state_mutex};
      prune(uploads);
      upload_t upload;
      upload.created = std::chrono::steady_clock::now();
      uploads.emplace(id, std::move(upload));
    }

    pt::ptree tree;
    tree.put("root.<xmlattr>.status_code", 200);
    tree.put("root.id", id);
    send_xml(response, tree);
  }

  void handle_upload_chunk(resp_https_t response, req_https_t request) {
    const auto args = request->parse_query_string();
    const auto id = get_string(args, "id");
    const auto kind = get_string(args, "kind");
    const auto offset = get_uint(args, "offset").value_or(0);
    const auto body = request->content.string();
    if (body.size() > max_chunk_size) {
      send_error(response, 413, "Chunk too large");
      return;
    }

    std::lock_guard lock {state_mutex};
    auto it = uploads.find(id);
    if (it == uploads.end()) {
      send_error(response, 404, "Unknown upload");
      return;
    }
    auto &upload = it->second;

    if (kind == "text" || kind == "image") {
      auto &target = kind == "text" ? upload.text : upload.image;
      if (!target) {
        target.emplace();
      }
      if (offset != target->size() || target->size() + body.size() > max_memory_payload) {
        send_error(response, 400, "Unexpected chunk offset");
        return;
      }
      target->append(body);
    }
    else if (kind == "file" || kind == "dir") {
      const auto relative = from_hex(get_string(args, "path"));
      if (!relative || !is_safe_relative_path(*relative)) {
        send_error(response, 400, "Invalid path");
        return;
      }

      std::error_code ec;
      if (upload.root.empty()) {
        upload.root = platform::incoming_root() / make_transfer_folder_name();
        fs::create_directories(upload.root, ec);
        if (ec) {
          upload.root.clear();
          send_error(response, 500, "Unable to create the transfer folder");
          return;
        }
      }

      const auto target = upload.root / path_from_utf8(*relative);
      const auto top = top_level_of(*relative);
      if (std::find(upload.top_level.begin(), upload.top_level.end(), top) == upload.top_level.end()) {
        upload.top_level.push_back(top);
      }

      if (kind == "dir") {
        fs::create_directories(target, ec);
      }
      else {
        fs::create_directories(target.parent_path(), ec);
        const auto current = fs::exists(target, ec) ? fs::file_size(target, ec) : 0;
        if (offset != 0 && offset != current) {
          send_error(response, 400, "Unexpected chunk offset");
          return;
        }
        std::ofstream out(target, std::ios::binary | (offset == 0 ? std::ios::trunc : std::ios::app));
        out.write(body.data(), static_cast<std::streamsize>(body.size()));
        if (!out) {
          send_error(response, 500, "Unable to write the file");
          return;
        }
      }
      if (ec) {
        send_error(response, 500, "Unable to create the folder");
        return;
      }
    }
    else {
      send_error(response, 400, "Unknown chunk kind");
      return;
    }

    pt::ptree tree;
    tree.put("root.<xmlattr>.status_code", 200);
    send_xml(response, tree);
  }

  void handle_upload_finish(resp_https_t response, req_https_t request) {
    const auto args = request->parse_query_string();
    const auto id = get_string(args, "id");

    upload_t upload;
    {
      std::lock_guard lock {state_mutex};
      auto it = uploads.find(id);
      if (it == uploads.end()) {
        send_error(response, 404, "Unknown upload");
        return;
      }
      upload = std::move(it->second);
      uploads.erase(it);
    }

    std::optional<std::string> dib;
    if (upload.image) {
      dib = dib_from_bmp(*upload.image);
      if (!dib) {
        send_error(response, 400, "The image is not a valid BMP file");
        return;
      }
    }

    std::vector<fs::path> files;
    for (const auto &name : upload.top_level) {
      files.push_back(upload.root / path_from_utf8(name));
    }

    if (!platform::write_clipboard(upload.text, dib, files)) {
      send_error(response, 500, "Unable to set the host clipboard");
      return;
    }

    pt::ptree tree;
    tree.put("root.<xmlattr>.status_code", 200);
    if (!upload.root.empty()) {
      tree.put("root.folder", to_hex(path_to_utf8(upload.root)));
    }
    send_xml(response, tree);
  }
}  // namespace clipboard_sync
