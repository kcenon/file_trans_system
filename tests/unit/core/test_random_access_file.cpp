#include <gtest/gtest.h>

#include <kcenon/file_transfer/core/types.h>
#include "../../../src/core/random_access_file.h"

#include <array>
#include <cstddef>
#include <filesystem>
#include <vector>

namespace kcenon::file_transfer::test {

class RandomAccessFileTest : public ::testing::Test {
protected:
    void SetUp() override {
        test_dir_ = std::filesystem::temp_directory_path() /
                    ("fts_raf_test_" + transfer_id::generate().to_string());
        std::filesystem::create_directories(test_dir_);
    }

    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(test_dir_, ec);
    }

    std::filesystem::path test_dir_;
};

TEST_F(RandomAccessFileTest, OpenMissingFilesReturnsErrors) {
    auto missing_read = detail::random_access_file::open_read(test_dir_ / "missing.bin");
    ASSERT_FALSE(missing_read.has_value());
    EXPECT_EQ(missing_read.error().code, error_code::file_read_error);

    auto missing_rw = detail::random_access_file::open_read_write(test_dir_ / "missing_rw.bin", false);
    ASSERT_FALSE(missing_rw.has_value());
    EXPECT_EQ(missing_rw.error().code, error_code::file_write_error);
}

TEST_F(RandomAccessFileTest, PositionalReadWriteSyncAndClosedHandleErrors) {
    const auto path = test_dir_ / "positional.bin";
    auto rw_res = detail::random_access_file::open_read_write(path, true);
    ASSERT_TRUE(rw_res.has_value());
    auto rw = std::move(rw_res.value());
    EXPECT_TRUE(rw->is_open());

    // Empty spans succeed cleanly
    EXPECT_TRUE(rw->pwrite_exact(0, std::span<const std::byte>{}).has_value());
    EXPECT_TRUE(rw->pread_exact(0, std::span<std::byte>{}).has_value());

    const std::array<std::byte, 4> tail{std::byte{0x44}, std::byte{0x55}, std::byte{0x66}, std::byte{0x77}};
    const std::array<std::byte, 4> head{std::byte{0x11}, std::byte{0x22}, std::byte{0x33}, std::byte{0x34}};
    ASSERT_TRUE(rw->pwrite_exact(8, tail).has_value());
    ASSERT_TRUE(rw->pwrite_exact(0, head).has_value());
    ASSERT_TRUE(rw->sync().has_value());

    std::vector<std::byte> read_buf(4);
    auto r_head = rw->pread_exact(0, read_buf);
    ASSERT_TRUE(r_head.has_value());
    EXPECT_EQ(r_head.value(), 4U);
    EXPECT_TRUE(std::equal(read_buf.begin(), read_buf.end(), head.begin()));

    auto r_tail = rw->pread_exact(8, read_buf);
    ASSERT_TRUE(r_tail.has_value());
    EXPECT_EQ(r_tail.value(), 4U);
    EXPECT_TRUE(std::equal(read_buf.begin(), read_buf.end(), tail.begin()));

    // Reading past EOF fails cleanly
    std::vector<std::byte> too_much(16);
    auto eof_res = rw->pread_exact(8, too_much);
    ASSERT_FALSE(eof_res.has_value());
    EXPECT_EQ(eof_res.error().code, error_code::file_read_error);

    // Closed handle returns errors on every operation and close() is idempotent
    rw->close();
    rw->close();
    EXPECT_FALSE(rw->is_open());
    EXPECT_FALSE(rw->pwrite_exact(0, head).has_value());
    EXPECT_FALSE(rw->pread_exact(0, read_buf).has_value());
    EXPECT_FALSE(rw->sync().has_value());
}

TEST_F(RandomAccessFileTest, OpenReadDeleteOnCloseRemovesFile) {
    const auto path = test_dir_ / "ephemeral.bin";
    {
        auto created = detail::random_access_file::open_read_write(path, true);
        ASSERT_TRUE(created.has_value());
        const std::array<std::byte, 3> bytes{std::byte{'a'}, std::byte{'b'}, std::byte{'c'}};
        ASSERT_TRUE(created.value()->pwrite_exact(0, bytes).has_value());
        created.value()->close();
    }
    ASSERT_TRUE(std::filesystem::exists(path));

    auto reader_res = detail::random_access_file::open_read(path, true);
    ASSERT_TRUE(reader_res.has_value());
    std::array<std::byte, 3> out{};
    ASSERT_TRUE(reader_res.value()->pread_exact(0, out).has_value());
    reader_res.value()->close();
    EXPECT_FALSE(std::filesystem::exists(path));
}

}  // namespace kcenon::file_transfer::test
