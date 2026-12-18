// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include "gtest/gtest.h"
#include "cangjie/Driver/TempFileManager.h"
#include "cangjie/Driver/TempFileInfo.h"
#include "cangjie/Option/Option.h"
#include "cangjie/Utils/FileUtil.h"

#include <cstdio>

#ifdef _WIN32
#include <filesystem>
#else
#include <cstdlib>
#endif

using namespace Cangjie;

struct ScopedDirRemover {
    std::string dir;
    ~ScopedDirRemover()
    {
        if (!dir.empty()) {
            FileUtil::RemoveDirectoryRecursively(dir);
        }
    }
};

class TempFileManagerTest : public ::testing::Test {
protected:
    void SetUp() override
    {
    }
};

TEST_F(TempFileManagerTest, WindowsOutputSuffixTest)
{
    GlobalOptions options;
    options.target.os = Triple::OSType::WINDOWS;
    TempFileManager::Instance().Init(options, false);
    TempFileInfo info;
    info.fileName = "test";
    auto newInfo = TempFileManager::Instance().CreateNewFileInfo(info, TempFileKind::O_EXE);
    ASSERT_EQ(FileUtil::GetFileName(newInfo.filePath), "main.exe");
    newInfo = TempFileManager::Instance().CreateNewFileInfo(info, TempFileKind::O_DYLIB);
    ASSERT_EQ(FileUtil::GetFileName(newInfo.filePath), "libtest.dll");
    newInfo = TempFileManager::Instance().CreateNewFileInfo(info, TempFileKind::O_STATICLIB);
    ASSERT_EQ(FileUtil::GetFileName(newInfo.filePath), "libtest.a");
}

TEST_F(TempFileManagerTest, LinuxOutputSuffixTest)
{
    GlobalOptions options;
    options.target.os = Triple::OSType::LINUX;
    TempFileManager::Instance().Init(options, false);
    TempFileInfo info;
    info.fileName = "test";
    auto newInfo = TempFileManager::Instance().CreateNewFileInfo(info, TempFileKind::O_EXE);
    ASSERT_EQ(FileUtil::GetFileName(newInfo.filePath), "main");
    newInfo = TempFileManager::Instance().CreateNewFileInfo(info, TempFileKind::O_DYLIB);
    ASSERT_EQ(FileUtil::GetFileName(newInfo.filePath), "libtest.so");
    newInfo = TempFileManager::Instance().CreateNewFileInfo(info, TempFileKind::O_STATICLIB);
    ASSERT_EQ(FileUtil::GetFileName(newInfo.filePath), "libtest.a");
}

TEST_F(TempFileManagerTest, CreateRspFileReturnsEmptyWhenWriteFails)
{
    GlobalOptions options;
    ASSERT_TRUE(TempFileManager::Instance().Init(options, false));
    // A first successful call reveals the per-run temp directory.
    const std::string okPath = TempFileManager::Instance().CreateRspFile("-o\nok.o\n");
    ASSERT_FALSE(okPath.empty());
    const auto sep = okPath.find_last_of("/\\");
    ASSERT_NE(sep, std::string::npos);
    const std::string tempDir = okPath.substr(0, sep);
    // Replace the temp directory with a regular file: opening anything under
    // it fails with ENOTDIR — a filesystem semantic even root cannot bypass
    // (unlike permission bits). CreateRspFile must return "" instead of a
    // half-written path.
    ASSERT_TRUE(FileUtil::RemoveDirectoryRecursively(tempDir));
    ASSERT_TRUE(FileUtil::WriteToFile(tempDir, "x"));
    const std::string failedPath = TempFileManager::Instance().CreateRspFile("-o\nbad.o\n");
    EXPECT_EQ(failedPath, "");
    ::remove(tempDir.c_str()); // remove the placeholder file
}

#ifdef _WIN32
TEST_F(TempFileManagerTest, DeleteTempFilesDoesNotFollowDirectoryLinks)
{
    GlobalOptions options;
    auto& manager = TempFileManager::Instance();
    ASSERT_TRUE(manager.Init(options, false));
    const auto rsp = manager.CreateRspFile("input.o");
    ASSERT_FALSE(rsp.empty());
    const auto dir = FileUtil::GetDirPath(rsp);
    const auto target = dir + "_outside";
    std::error_code ec;
    ASSERT_TRUE(std::filesystem::create_directory(target, ec)) << ec.message();
    ScopedDirRemover guard{target};
    const auto marker = FileUtil::JoinPath(target, "keep.txt");
    ASSERT_TRUE(FileUtil::WriteToFile(marker, "keep"));
    const auto link = FileUtil::JoinPath(dir, "link");
    std::filesystem::create_directory_symlink(std::filesystem::absolute(target), link, ec);
    if (ec) {
        manager.DeleteTempFiles();
        GTEST_SKIP() << "Cannot create directory symlink: " << ec.message();
    }

    manager.DeleteTempFiles();
    EXPECT_FALSE(FileUtil::FileExist(dir));
    EXPECT_TRUE(FileUtil::FileExist(marker));
}
#else
TEST_F(TempFileManagerTest, CreateRspFileWithSaveTempsKeepsFile)
{
    // --save-temps: the response file is written into the user directory and
    // must NOT be registered for end-of-run deletion.
    char dirTemplate[] = "/tmp/rsp_savetemps_XXXXXX";
    char *created = mkdtemp(dirTemplate);
    ASSERT_NE(created, nullptr);
    ScopedDirRemover guard{created};
    const std::string saveTempsDir(created);

    GlobalOptions options;
    options.saveTemps = true;
    options.tempFolderPath = saveTempsDir;
    ASSERT_TRUE(TempFileManager::Instance().Init(options, false));
    const std::string rspPath = TempFileManager::Instance().CreateRspFile("-o\nkept.o\n");
    ASSERT_FALSE(rspPath.empty());
    EXPECT_EQ(FileUtil::GetDirPath(rspPath), saveTempsDir);

    std::string failedReason;
    const auto written = FileUtil::ReadFileContent(rspPath, failedReason);
    ASSERT_TRUE(written.has_value()) << failedReason;
    EXPECT_EQ(*written, "-o\nkept.o\n");

    // The save-temps directory is not registered for deletion: the response
    // file survives the end-of-run cleanup.
    TempFileManager::Instance().DeleteTempFiles();
    EXPECT_TRUE(FileUtil::FileExist(rspPath));
    EXPECT_TRUE(FileUtil::RemoveDirectoryRecursively(saveTempsDir));
}
#endif