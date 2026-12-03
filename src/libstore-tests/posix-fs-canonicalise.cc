#include <gtest/gtest.h>

#include "nix/store/posix-fs-canonicalise.hh"
#include "nix/store/build-result.hh"
#include "nix/util/file-system.hh"

#include <fcntl.h>
#include <unistd.h>

#if NIX_SUPPORT_ACL
#  include <sys/xattr.h>
#endif

namespace nix {

#ifndef _WIN32

class CanonicaliseTest : public ::testing::Test
{
    AutoDelete delTmpDir;

protected:
    std::filesystem::path tmpDir;
#  if NIX_SUPPORT_ACL
    StringSet ignoredAcls;
#  endif

    void SetUp() override
    {
        tmpDir = createTempDir();
        delTmpDir = AutoDelete(tmpDir, true);
    }

    CanonicalizePathMetadataOptions options(std::optional<std::pair<uid_t, uid_t>> uidRange = std::nullopt)
    {
        return {.uidRange = uidRange, NIX_WHEN_SUPPORT_ACLS(ignoredAcls)};
    }

    void makeTree(const std::filesystem::path & root)
    {
        std::filesystem::create_directories(root / "sub" / "deeper");
        writeFile(root / "file", "data");
        writeFile(root / "exec", "#!/bin/sh");
        chmod(root / "exec", 0755);
        writeFile(root / "sub" / "deeper" / "readonly", "x");
        chmod(root / "sub" / "deeper" / "readonly", 0444);
        std::filesystem::create_symlink("file", root / "link");
        std::filesystem::create_symlink("/nonexistent", root / "sub" / "dangling");
        std::filesystem::create_hard_link(root / "file", root / "sub" / "hardlink");
        chmod(root / "sub", 0700);
    }
};

TEST_F(CanonicaliseTest, tree)
{
    auto root = tmpDir / "out";
    makeTree(root);
    auto atime = lstat(root / "file").st_atime;

    canonicalisePathMetaData(root, options());

    auto expect = [&](const std::filesystem::path & rel, mode_t mode) {
        auto st = lstat(root / rel);
        EXPECT_EQ(st.st_mtime, 1) << rel;
        if (!S_ISLNK(st.st_mode))
            EXPECT_EQ(st.st_mode & ~S_IFMT, mode) << rel;
    };
    expect("", 0555);
    expect("file", 0444);
    expect("exec", 0555);
    expect("link", 0);
    expect("sub", 0555);
    expect("sub/deeper", 0555);
    expect("sub/deeper/readonly", 0444);
    expect("sub/dangling", 0);
    expect("sub/hardlink", 0444);
    EXPECT_EQ(lstat(root / "file").st_atime, atime);
    EXPECT_EQ(readLink(root / "link"), "file");
}

TEST_F(CanonicaliseTest, singleFileAndSymlink)
{
    writeFile(tmpDir / "file", "data");
    chmod(tmpDir / "file", 0600);
    std::filesystem::create_symlink("file", tmpDir / "link");

    canonicalisePathMetaData(tmpDir / "file", options());
    canonicalisePathMetaData(tmpDir / "link", options());

    EXPECT_EQ(lstat(tmpDir / "file").st_mode & ~S_IFMT, 0444);
    EXPECT_EQ(lstat(tmpDir / "file").st_mtime, 1);
    EXPECT_EQ(lstat(tmpDir / "link").st_mtime, 1);
}

TEST_F(CanonicaliseTest, uidRange)
{
    auto root = tmpDir / "out";
    makeTree(root);
    uid_t uid = geteuid();

    InodesSeen inodesSeen;
    canonicalisePathMetaData(root, options(std::pair{uid, uid}), inodesSeen);
    EXPECT_TRUE(inodesSeen.count(Inode(lstat(root / "file").st_dev, lstat(root / "file").st_ino)));

    auto other = tmpDir / "other";
    makeTree(other);
    uid_t notUs = uid == 12345 ? 12346 : 12345;
    EXPECT_THROW(canonicalisePathMetaData(other, options(std::pair{notUs, notUs})), BuildError);
}

TEST_F(CanonicaliseTest, unsupportedType)
{
    auto root = tmpDir / "out";
    std::filesystem::create_directories(root);
    ASSERT_EQ(mkfifo((root / "fifo").c_str(), 0644), 0);
    EXPECT_THROW(canonicalisePathMetaData(root, options()), Error);
}

TEST_F(CanonicaliseTest, errorNamesNestedPath)
{
    auto root = tmpDir / "out";
    std::filesystem::create_directories(root / "sub" / "deeper");
    ASSERT_EQ(mkfifo((root / "sub" / "deeper" / "fifo").c_str(), 0644), 0);
    try {
        canonicalisePathMetaData(root, options());
        FAIL() << "no error";
    } catch (Error & e) {
        std::string msg = e.what();
        EXPECT_NE(msg.find((root / "sub" / "deeper" / "fifo").string()), std::string::npos) << msg;
        EXPECT_NE(msg.find("has an unsupported type"), std::string::npos) << msg;
    }
}

#  if NIX_SUPPORT_ACL
TEST_F(CanonicaliseTest, stripsXAttrs)
{
    auto root = tmpDir / "out";
    makeTree(root);
    ignoredAcls = {"user.nix-keep"};
    for (auto rel : {"file", "sub", "sub/deeper/readonly"}) {
        auto path = (root / rel).string();
        chmod(path.c_str(), 0755);
        if (setxattr(path.c_str(), "user.nix-drop", "1", 1, 0) == -1 && (errno == ENOTSUP || errno == EPERM))
            GTEST_SKIP() << "no user extended attributes in " << tmpDir;
        ASSERT_EQ(setxattr(path.c_str(), "user.nix-drop", "1", 1, 0), 0) << rel;
        ASSERT_EQ(setxattr(path.c_str(), "user.nix-keep", "1", 1, 0), 0) << rel;
    }

    canonicalisePathMetaData(root, options());

    for (auto rel : {"file", "sub", "sub/deeper/readonly"}) {
        char buf[256];
        auto n = llistxattr((root / rel).c_str(), buf, sizeof(buf));
        ASSERT_GE(n, 0) << rel;
        EXPECT_EQ(std::string(buf, n), std::string("user.nix-keep", sizeof("user.nix-keep"))) << rel;
    }
}
#  endif

#endif

} // namespace nix
