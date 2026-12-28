// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "common/common.h"
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace vfs {
class ByteSource;
}

namespace frontend {
struct GameInfo {
	std::filesystem::path path;
	std::string title, id;
	u64 size = 0;
	std::vector<u8> icon;
};
bool IsDisc(const std::filesystem::path &path);
bool DescribeGame(const std::filesystem::path &path, GameInfo &game);
// Describe a file already open as a random-access source; displayPath supplies the name/extension.
bool DescribeGame(std::unique_ptr<vfs::ByteSource> source, const std::filesystem::path &displayPath, GameInfo &game);
std::vector<u8> ReadPic1(const std::filesystem::path &path);
// Filesystem failures throw filesystem_error; callers decide how to display them.
std::vector<GameInfo> ScanGames(const std::filesystem::path &directory);
}  // namespace frontend
