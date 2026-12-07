/**
 * @file tests/unit/test_clipboard_sync.cpp
 * @brief Regression coverage for clipboard and file transfer helpers.
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>

// local includes
#include <src/clipboard_sync.h>

namespace fs = std::filesystem;

TEST(ClipboardSyncHexTest, RoundTripsArbitraryBytes) {
  const std::string data("\x00\x01\x7f\x80\xff text", 10);
  const auto hex = clipboard_sync::to_hex(data);

  EXPECT_EQ(hex, "00017f80ff2074657874");
  EXPECT_EQ(clipboard_sync::from_hex(hex), data);
  EXPECT_EQ(clipboard_sync::from_hex("00017F80FF2074657874"), data);
}

TEST(ClipboardSyncHexTest, RejectsMalformedInput) {
  EXPECT_FALSE(clipboard_sync::from_hex("abc"));
  EXPECT_FALSE(clipboard_sync::from_hex("zz"));
  EXPECT_EQ(clipboard_sync::from_hex(""), std::string {});
}

TEST(ClipboardSyncPathTest, AcceptsNormalRelativePaths) {
  EXPECT_TRUE(clipboard_sync::is_safe_relative_path("photo.png"));
  EXPECT_TRUE(clipboard_sync::is_safe_relative_path("folder/sub folder/tệp.txt"));
  EXPECT_TRUE(clipboard_sync::is_safe_relative_path("console.log"));
}

TEST(ClipboardSyncPathTest, RejectsTraversalAndReservedNames) {
  EXPECT_FALSE(clipboard_sync::is_safe_relative_path(""));
  EXPECT_FALSE(clipboard_sync::is_safe_relative_path("../evil"));
  EXPECT_FALSE(clipboard_sync::is_safe_relative_path("a/../../evil"));
  EXPECT_FALSE(clipboard_sync::is_safe_relative_path("./a"));
  EXPECT_FALSE(clipboard_sync::is_safe_relative_path("/absolute"));
  EXPECT_FALSE(clipboard_sync::is_safe_relative_path("a//b"));
  EXPECT_FALSE(clipboard_sync::is_safe_relative_path("a/"));
  EXPECT_FALSE(clipboard_sync::is_safe_relative_path("C:/Windows"));
  EXPECT_FALSE(clipboard_sync::is_safe_relative_path("a\\b"));
  EXPECT_FALSE(clipboard_sync::is_safe_relative_path("name."));
  EXPECT_FALSE(clipboard_sync::is_safe_relative_path("name "));
  EXPECT_FALSE(clipboard_sync::is_safe_relative_path("con"));
  EXPECT_FALSE(clipboard_sync::is_safe_relative_path("dir/NUL.txt"));
  EXPECT_FALSE(clipboard_sync::is_safe_relative_path("com1"));
  EXPECT_FALSE(clipboard_sync::is_safe_relative_path("bad\x01name"));
}

namespace {
  /**
   * @brief Build a 2x1 24-bit packed DIB.
   *
   * @return Packed DIB bytes.
   */
  std::string make_test_dib() {
    std::string dib(40, '\0');
    dib[0] = 40;  // biSize
    dib[4] = 2;  // biWidth
    dib[8] = 1;  // biHeight
    dib[12] = 1;  // biPlanes
    dib[14] = 24;  // biBitCount
    dib.append("\x01\x02\x03\x04\x05\x06\x00\x00", 8);  // 2 pixels + row padding
    return dib;
  }
}  // namespace

TEST(ClipboardSyncBitmapTest, RoundTripsBetweenDibAndBmp) {
  const auto dib = make_test_dib();
  const auto bmp = clipboard_sync::bmp_from_dib(dib);
  ASSERT_TRUE(bmp);
  EXPECT_EQ(bmp->substr(0, 2), "BM");
  EXPECT_EQ(bmp->size(), dib.size() + 14);
  EXPECT_EQ(static_cast<unsigned char>((*bmp)[10]), 54);  // pixel offset
  EXPECT_EQ(clipboard_sync::dib_from_bmp(*bmp), dib);
}

TEST(ClipboardSyncBitmapTest, RemovesGapBeforePixelData) {
  const auto dib = make_test_dib();
  auto bmp = *clipboard_sync::bmp_from_dib(dib);
  bmp.insert(54, "GAP!");
  bmp[10] = 58;

  EXPECT_EQ(clipboard_sync::dib_from_bmp(bmp), dib);
}

TEST(ClipboardSyncBitmapTest, RejectsInvalidImages) {
  EXPECT_FALSE(clipboard_sync::bmp_from_dib("short"));
  EXPECT_FALSE(clipboard_sync::dib_from_bmp("not a bitmap"));

  auto dib = make_test_dib();
  dib[14] = 8;  // 8-bit image needs a palette that is missing
  EXPECT_FALSE(clipboard_sync::bmp_from_dib(dib));
}

TEST(ClipboardSyncEntriesTest, ListsFilesAndNestedFolders) {
  const auto root = fs::temp_directory_path() / "sunshine_clipboard_sync_test";  // NOSONAR(cpp:S5443): safe for tests
  fs::remove_all(root);
  fs::create_directories(root / "folder" / "empty");
  std::ofstream(root / "single.txt") << "abc";
  std::ofstream(root / "folder" / "inner.bin") << "12345";

  const auto entries = clipboard_sync::enumerate_entries({root / "single.txt", root / "folder", root / "missing"});
  fs::remove_all(root);

  auto lookup = [&entries](const std::string &path) {
    return std::find_if(entries.begin(), entries.end(), [&path](const auto &entry) {
      return entry.relative_path == path;
    });
  };

  ASSERT_EQ(entries.size(), 4);
  ASSERT_NE(lookup("single.txt"), entries.end());
  EXPECT_EQ(lookup("single.txt")->kind, clipboard_sync::entry_kind_e::file);
  EXPECT_EQ(lookup("single.txt")->size, 3);
  ASSERT_NE(lookup("folder"), entries.end());
  EXPECT_EQ(lookup("folder")->kind, clipboard_sync::entry_kind_e::directory);
  ASSERT_NE(lookup("folder/empty"), entries.end());
  EXPECT_EQ(lookup("folder/empty")->kind, clipboard_sync::entry_kind_e::directory);
  ASSERT_NE(lookup("folder/inner.bin"), entries.end());
  EXPECT_EQ(lookup("folder/inner.bin")->size, 5);
}

TEST(ClipboardSyncFolderTest, CreatesSafeUniqueNames) {
  const auto first = clipboard_sync::make_transfer_folder_name();
  const auto second = clipboard_sync::make_transfer_folder_name();

  EXPECT_TRUE(clipboard_sync::is_safe_relative_path(first));
  EXPECT_NE(first, second);
}
