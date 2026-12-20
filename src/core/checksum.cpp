/**
 * @file checksum.cpp
 * @brief Implementation of checksum utilities
 */

#include <kcenon/file_transfer/core/checksum.h>

#ifdef FILE_TRANS_HAS_OPENSSL
#include <openssl/evp.h>
#endif

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <fstream>
#include <new>
#include <vector>

namespace kcenon::file_transfer {

namespace {

// CRC32 polynomial (IEEE 802.3)
constexpr uint32_t CRC32_POLYNOMIAL = 0xEDB88320;

// Generate slice-by-8 CRC32 lookup tables at compile time
consteval auto generate_crc32_tables() -> std::array<std::array<uint32_t, 256>, 8> {
    std::array<std::array<uint32_t, 256>, 8> tables{};

    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t crc = i;
        for (int j = 0; j < 8; ++j) {
            if (crc & 1U) {
                crc = (crc >> 1) ^ CRC32_POLYNOMIAL;
            } else {
                crc >>= 1;
            }
        }
        tables[0][i] = crc;
    }

    for (std::size_t t = 1; t < 8; ++t) {
        for (std::size_t i = 0; i < 256; ++i) {
            const uint32_t prev = tables[t - 1][i];
            tables[t][i] = tables[0][prev & 0xFFU] ^ (prev >> 8);
        }
    }

    return tables;
}

constexpr auto CRC32_TABLES = generate_crc32_tables();

// Convert 32-byte digest to lowercase hex without ostringstream overhead
auto hash_to_hex(const std::array<uint8_t, 32>& hash) -> std::string {
    static constexpr char hex_digits[] = "0123456789abcdef";
    std::string out;
    out.resize(64);
    for (std::size_t i = 0; i < hash.size(); ++i) {
        out[i * 2] = hex_digits[hash[i] >> 4];
        out[i * 2 + 1] = hex_digits[hash[i] & 0x0FU];
    }
    return out;
}

#ifndef FILE_TRANS_HAS_OPENSSL
// Portable SHA-256 fallback constants and transform
constexpr std::array<uint32_t, 64> SHA256_K = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1,
    0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
    0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
    0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
    0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
    0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
    0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

constexpr std::array<uint32_t, 8> SHA256_H0 = {0x6a09e667, 0xbb67ae85, 0x3c6ef372,
                                               0xa54ff53a, 0x510e527f, 0x9b05688c,
                                               0x1f83d9ab, 0x5be0cd19};

constexpr auto rotr(uint32_t x, int n) -> uint32_t {
    return (x >> n) | (x << (32 - n));
}

void sha256_transform(std::array<uint32_t, 8>& state, const uint8_t* block) {
    std::array<uint32_t, 64> w{};

    for (int i = 0; i < 16; ++i) {
        w[i] = (static_cast<uint32_t>(block[i * 4]) << 24) |
               (static_cast<uint32_t>(block[i * 4 + 1]) << 16) |
               (static_cast<uint32_t>(block[i * 4 + 2]) << 8) |
               static_cast<uint32_t>(block[i * 4 + 3]);
    }

    for (int i = 16; i < 64; ++i) {
        const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    uint32_t a = state[0];
    uint32_t b = state[1];
    uint32_t c = state[2];
    uint32_t d = state[3];
    uint32_t e = state[4];
    uint32_t f = state[5];
    uint32_t g = state[6];
    uint32_t h = state[7];

    for (int i = 0; i < 64; ++i) {
        const uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
        const uint32_t ch = (e & f) ^ (~e & g);
        const uint32_t temp1 = h + S1 + ch + SHA256_K[i] + w[i];
        const uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
        const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        const uint32_t temp2 = S0 + maj;

        h = g;
        g = f;
        f = e;
        e = d + temp1;
        d = c;
        c = b;
        b = a;
        a = temp1 + temp2;
    }

    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;
}

struct scalar_sha256_state {
    std::array<uint32_t, 8> state = SHA256_H0;
    std::array<uint8_t, 64> block{};
    std::size_t block_pos{0};
    uint64_t total_bytes{0};

    void reset() {
        state = SHA256_H0;
        block.fill(0);
        block_pos = 0;
        total_bytes = 0;
    }

    void update(const uint8_t* data, std::size_t length) {
        if (length == 0) return;
        total_bytes += length;

        if (block_pos > 0) {
            const std::size_t take = std::min(length, 64 - block_pos);
            std::memcpy(block.data() + block_pos, data, take);
            block_pos += take;
            data += take;
            length -= take;
            if (block_pos == 64) {
                sha256_transform(state, block.data());
                block_pos = 0;
            }
        }

        while (length >= 64) {
            sha256_transform(state, data);
            data += 64;
            length -= 64;
        }

        if (length > 0) {
            std::memcpy(block.data(), data, length);
            block_pos = length;
        }
    }

    auto finalize_bytes() -> std::array<uint8_t, 32> {
        auto s = state;
        auto blk = block;
        std::size_t pos = block_pos;
        const uint64_t bit_length = total_bytes * 8;

        blk[pos++] = 0x80;
        if (pos > 56) {
            while (pos < 64) {
                blk[pos++] = 0;
            }
            sha256_transform(s, blk.data());
            pos = 0;
        }
        while (pos < 56) {
            blk[pos++] = 0;
        }
        for (int i = 7; i >= 0; --i) {
            blk[pos++] = static_cast<uint8_t>(bit_length >> (i * 8));
        }
        sha256_transform(s, blk.data());

        std::array<uint8_t, 32> hash{};
        for (int i = 0; i < 8; ++i) {
            hash[i * 4] = static_cast<uint8_t>(s[i] >> 24);
            hash[i * 4 + 1] = static_cast<uint8_t>(s[i] >> 16);
            hash[i * 4 + 2] = static_cast<uint8_t>(s[i] >> 8);
            hash[i * 4 + 3] = static_cast<uint8_t>(s[i]);
        }
        return hash;
    }
};
#endif

constexpr std::size_t kFileReadBufferSize = 256 * 1024;

}  // namespace

struct sha256_hasher::impl {
#ifdef FILE_TRANS_HAS_OPENSSL
    EVP_MD_CTX* ctx{nullptr};
    const EVP_MD* md{nullptr};

    impl() : ctx(EVP_MD_CTX_new()), md(EVP_sha256()) {
        if (!ctx || !md || EVP_DigestInit_ex(ctx, md, nullptr) != 1) {
            if (ctx) EVP_MD_CTX_free(ctx);
            throw std::bad_alloc();
        }
    }

    ~impl() {
        if (ctx) {
            EVP_MD_CTX_free(ctx);
        }
    }

    void reset() {
        if (EVP_DigestInit_ex(ctx, md, nullptr) != 1) {
            throw std::bad_alloc();
        }
    }

    void update(std::span<const std::byte> data) {
        if (data.empty()) return;
        EVP_DigestUpdate(ctx, data.data(), data.size());
    }

    auto finalize_bytes() -> std::array<uint8_t, 32> {
        std::array<uint8_t, 32> out{};
        unsigned int out_len = 0;
        EVP_DigestFinal_ex(ctx, out.data(), &out_len);
        return out;
    }
#else
    scalar_sha256_state scalar;

    void reset() { scalar.reset(); }

    void update(std::span<const std::byte> data) {
        if (data.empty()) return;
        scalar.update(reinterpret_cast<const uint8_t*>(data.data()), data.size());
    }

    auto finalize_bytes() -> std::array<uint8_t, 32> {
        return scalar.finalize_bytes();
    }
#endif
};

sha256_hasher::sha256_hasher() : impl_(std::make_unique<impl>()) {}
sha256_hasher::~sha256_hasher() = default;
sha256_hasher::sha256_hasher(sha256_hasher&&) noexcept = default;
auto sha256_hasher::operator=(sha256_hasher&&) noexcept -> sha256_hasher& = default;

void sha256_hasher::update(std::span<const std::byte> data) {
    if (impl_) {
        impl_->update(data);
    }
}

auto sha256_hasher::finalize_bytes() -> std::array<uint8_t, 32> {
    if (!impl_) {
        return {};
    }
    return impl_->finalize_bytes();
}

auto sha256_hasher::finalize() -> std::string {
    return hash_to_hex(finalize_bytes());
}

void sha256_hasher::reset() {
    if (!impl_) {
        impl_ = std::make_unique<impl>();
    } else {
        impl_->reset();
    }
}

auto checksum::crc32(std::span<const std::byte> data) -> uint32_t {
    uint32_t crc = 0xFFFFFFFFU;
    const auto* ptr = reinterpret_cast<const uint8_t*>(data.data());
    std::size_t len = data.size();

    if constexpr (std::endian::native == std::endian::little) {
        while (len >= 8) {
            uint64_t word = 0;
            std::memcpy(&word, ptr, sizeof(word));
            const uint32_t lo = static_cast<uint32_t>(word) ^ crc;
            const uint32_t hi = static_cast<uint32_t>(word >> 32);
            crc = CRC32_TABLES[7][lo & 0xFFU] ^
                  CRC32_TABLES[6][(lo >> 8) & 0xFFU] ^
                  CRC32_TABLES[5][(lo >> 16) & 0xFFU] ^
                  CRC32_TABLES[4][(lo >> 24) & 0xFFU] ^
                  CRC32_TABLES[3][hi & 0xFFU] ^
                  CRC32_TABLES[2][(hi >> 8) & 0xFFU] ^
                  CRC32_TABLES[1][(hi >> 16) & 0xFFU] ^
                  CRC32_TABLES[0][(hi >> 24) & 0xFFU];
            ptr += 8;
            len -= 8;
        }
    }

    while (len > 0) {
        const uint8_t index = static_cast<uint8_t>(crc ^ *ptr++);
        crc = CRC32_TABLES[0][index] ^ (crc >> 8);
        --len;
    }

    return crc ^ 0xFFFFFFFFU;
}

auto checksum::verify_crc32(std::span<const std::byte> data, uint32_t expected) -> bool {
    return crc32(data) == expected;
}

auto checksum::sha256_file_from(
    const std::filesystem::path& path,
    uint64_t offset,
    sha256_hasher& hasher) -> result<std::string> {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        return unexpected(
            error{error_code::file_not_found, "cannot open file: " + path.string()});
    }

    if (offset > 0) {
        file.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
        if (!file) {
            return unexpected(
                error{error_code::file_read_error, "cannot seek file: " + path.string()});
        }
    }

    std::vector<std::byte> buffer(kFileReadBufferSize);
    while (file) {
        file.read(reinterpret_cast<char*>(buffer.data()),
                  static_cast<std::streamsize>(buffer.size()));
        const auto bytes_read = file.gcount();
        if (bytes_read > 0) {
            hasher.update(std::span<const std::byte>(
                buffer.data(), static_cast<std::size_t>(bytes_read)));
        }
        if (file.bad()) {
            return unexpected(
                error{error_code::file_read_error, "failed reading file: " + path.string()});
        }
    }

    return hasher.finalize();
}

auto checksum::sha256_file(const std::filesystem::path& path) -> result<std::string> {
    sha256_hasher hasher;
    return sha256_file_from(path, 0, hasher);
}

auto checksum::verify_sha256(const std::filesystem::path& path, const std::string& expected)
    -> bool {
    auto result = sha256_file(path);
    if (!result) {
        return false;
    }
    return result.value() == expected;
}

auto checksum::sha256(std::span<const std::byte> data) -> std::string {
#ifdef FILE_TRANS_HAS_OPENSSL
    std::array<uint8_t, 32> hash{};
    unsigned int out_len = 0;
    if (EVP_Digest(data.data(), data.size(), hash.data(), &out_len, EVP_sha256(), nullptr) == 1) {
        return hash_to_hex(hash);
    }
    return {};
#else
    scalar_sha256_state scalar;
    if (!data.empty()) {
        scalar.update(reinterpret_cast<const uint8_t*>(data.data()), data.size());
    }
    return hash_to_hex(scalar.finalize_bytes());
#endif
}

}  // namespace kcenon::file_transfer
