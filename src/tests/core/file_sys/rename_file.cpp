// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/fs/path_util.h"
#include "core/file_sys/errors.h"
#include "core/file_sys/vfs/vfs_real.h"
#include "core/hle/service/filesystem/filesystem.h"

namespace {

struct TempDir {
    TempDir()
        : path{std::filesystem::temp_directory_path() /
               ("rename_file_test_" +
                std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()))} {
        std::filesystem::create_directories(path / "download");
        std::filesystem::create_directories(path / "files");
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
    std::filesystem::path path;
};

} // Anonymous namespace

TEST_CASE("RenameFile moves a file to another directory", "[core][file_sys]") {
    const TempDir temp;
    const auto vfs = std::make_shared<FileSys::RealVfsFilesystem>();
    const auto root = vfs->OpenDirectory(Common::FS::PathToUTF8String(temp.path),
                                         FileSys::OpenMode::ReadWrite);
    REQUIRE(root != nullptr);
    const Service::FileSystem::VfsDirectoryServiceWrapper fs{root};

    const std::vector<u8> data(48316, u8{0x5A});
    REQUIRE(fs.CreateFile("/download/a.bin", data.size()) == ResultSuccess);
    REQUIRE(root->GetFileRelative("download/a.bin")->WriteBytes(data) == data.size());

    REQUIRE(fs.RenameFile("/download/a.bin", "/files/a.bin") == ResultSuccess);
    REQUIRE_FALSE(std::filesystem::exists(temp.path / "download" / "a.bin"));
    REQUIRE(root->GetFileRelative("files/a.bin")->ReadAllBytes() == data);

    REQUIRE(fs.RenameFile("/download/missing.bin", "/files/missing.bin") ==
            FileSys::ResultPathNotFound);
}
