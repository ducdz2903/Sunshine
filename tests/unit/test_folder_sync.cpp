/**
 * @file tests/unit/test_folder_sync.cpp
 * @brief Regression coverage for folder sync helpers.
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>

// local includes
#include <src/folder_sync.h>

namespace fs = std::filesystem;

namespace {
  /**
   * @brief Create a fresh temporary sync root.
   *
   * @param name Folder name under the temporary directory.
   * @return Path of the empty folder.
   */
  fs::path make_root(const std::string &name) {
    const auto root = fs::temp_directory_path() / name;  // NOSONAR(cpp:S5443): safe for tests
    fs::remove_all(root);
    fs::create_directories(root);
    return root;
  }
}  // namespace

TEST(FolderSyncNameTest, IgnoresTemporaryAndSystemFiles) {
  EXPECT_TRUE(folder_sync::is_ignored_name(".moonlight-sync-trash"));
  EXPECT_TRUE(folder_sync::is_ignored_name("report.docx.moonlight-part"));
  EXPECT_TRUE(folder_sync::is_ignored_name("~$report.docx"));
  EXPECT_TRUE(folder_sync::is_ignored_name(".~lock.sheet.ods#"));
  EXPECT_TRUE(folder_sync::is_ignored_name("Thumbs.db"));
  EXPECT_TRUE(folder_sync::is_ignored_name("desktop.ini"));
  EXPECT_FALSE(folder_sync::is_ignored_name("report.docx"));
}

TEST(FolderSyncTimeTest, RoundTripsUnixMilliseconds) {
  constexpr std::int64_t ms = 1'765'000'000'123;
  EXPECT_EQ(folder_sync::to_unix_ms(folder_sync::from_unix_ms(ms)), ms);
}

TEST(FolderSyncPathTest, ResolvesOnlyPathsInsideTheRoot) {
  const auto root = make_root("sunshine_folder_sync_resolve");

  const auto inside = folder_sync::resolve_in_root(root, "a/b.txt");
  ASSERT_TRUE(inside);
  EXPECT_EQ(*inside, root / "a" / "b.txt");
  EXPECT_FALSE(folder_sync::resolve_in_root(root, "../outside.txt"));
  EXPECT_FALSE(folder_sync::resolve_in_root(root, ".moonlight-sync-trash/x.txt"));
  EXPECT_FALSE(folder_sync::resolve_in_root(root, "a/file.moonlight-part"));

  fs::remove_all(root);
}

TEST(FolderSyncScanTest, ListsFilesAndSkipsIgnoredEntries) {
  const auto root = make_root("sunshine_folder_sync_scan");
  fs::create_directories(root / "docs");
  fs::create_directories(root / ".moonlight-sync-trash" / "old");
  std::ofstream(root / "top.txt") << "abc";
  std::ofstream(root / "docs" / "inner.txt") << "12345";
  std::ofstream(root / "docs" / "~$lock.docx") << "x";
  std::ofstream(root / ".moonlight-sync-trash" / "old" / "gone.txt") << "x";
  std::ofstream(root / "docs" / "big.bin.moonlight-part") << "x";

  const auto entries = folder_sync::scan_folder(root);

  ASSERT_EQ(entries.size(), 2);
  auto lookup = [&entries](const std::string &path) {
    return std::ranges::find_if(entries, [&path](const auto &entry) {
      return entry.path == path;
    });
  };
  ASSERT_NE(lookup("top.txt"), entries.end());
  EXPECT_EQ(lookup("top.txt")->size, 3);
  ASSERT_NE(lookup("docs/inner.txt"), entries.end());
  EXPECT_EQ(lookup("docs/inner.txt")->size, 5);
  EXPECT_GT(lookup("docs/inner.txt")->mtime_ms, 0);

  fs::remove_all(root);
}

TEST(FolderSyncTrashTest, MovesDeletedFilesIntoTheTrash) {
  const auto root = make_root("sunshine_folder_sync_trash");
  fs::create_directories(root / "docs");
  std::ofstream(root / "docs" / "old.txt") << "abc";

  EXPECT_TRUE(folder_sync::move_to_trash(root, "docs/old.txt"));
  EXPECT_FALSE(fs::exists(root / "docs" / "old.txt"));
  EXPECT_TRUE(folder_sync::move_to_trash(root, "docs/missing.txt"));
  EXPECT_FALSE(folder_sync::move_to_trash(root, "../escape.txt"));

  bool found = false;
  for (const auto &entry : fs::recursive_directory_iterator(root / ".moonlight-sync-trash")) {
    found |= entry.path().filename() == "old.txt";
  }
  EXPECT_TRUE(found);

  fs::remove_all(root);
}
