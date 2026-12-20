/**
 * @file aes_gcm_engine.cpp
 * @brief AES-256-GCM encryption engine implementation
 */

#ifdef FILE_TRANS_ENABLE_ENCRYPTION

#include "kcenon/file_transfer/encryption/aes_gcm_engine.h"

#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/rand.h>

#include <algorithm>
#include <array>
#include <cstring>

namespace kcenon::file_transfer {

namespace {

/**
 * @brief Get OpenSSL error message
 */
auto get_openssl_error() -> std::string {
    unsigned long err = ERR_get_error();
    if (err == 0) {
        return "Unknown OpenSSL error";
    }
    std::array<char, 256> buffer{};
    ERR_error_string_n(err, buffer.data(), buffer.size());
    return std::string(buffer.data());
}

/**
 * @brief Securely zero memory
 */
void secure_zero_memory(void* ptr, std::size_t size) {
    if (ptr != nullptr && size > 0) {
        OPENSSL_cleanse(ptr, size);
    }
}

/**
 * @brief RAII wrapper for EVP_CIPHER_CTX
 */
class evp_cipher_ctx_wrapper {
public:
    evp_cipher_ctx_wrapper() : ctx_(EVP_CIPHER_CTX_new()) {}

    ~evp_cipher_ctx_wrapper() {
        if (ctx_) {
            EVP_CIPHER_CTX_free(ctx_);
        }
    }

    evp_cipher_ctx_wrapper(const evp_cipher_ctx_wrapper&) = delete;
    auto operator=(const evp_cipher_ctx_wrapper&) -> evp_cipher_ctx_wrapper& = delete;

    evp_cipher_ctx_wrapper(evp_cipher_ctx_wrapper&& other) noexcept
        : ctx_(other.ctx_) {
        other.ctx_ = nullptr;
    }

    auto operator=(evp_cipher_ctx_wrapper&& other) noexcept -> evp_cipher_ctx_wrapper& {
        if (this != &other) {
            if (ctx_) {
                EVP_CIPHER_CTX_free(ctx_);
            }
            ctx_ = other.ctx_;
            other.ctx_ = nullptr;
        }
        return *this;
    }

    [[nodiscard]] auto get() const -> EVP_CIPHER_CTX* { return ctx_; }
    [[nodiscard]] explicit operator bool() const { return ctx_ != nullptr; }

private:
    EVP_CIPHER_CTX* ctx_;
};

}  // namespace

// ============================================================================
// aes_gcm_stream_context::impl
// ============================================================================

struct aes_gcm_stream_context::impl {
    evp_cipher_ctx_wrapper ctx;
    std::vector<std::byte> key;
    encryption_metadata metadata;
    aes_gcm_config config;
    uint64_t bytes_processed = 0;
    uint64_t total_size = 0;
    bool is_encrypting = true;
    bool finalized = false;

    impl(std::span<const std::byte> key_data,
         bool encrypting,
         uint64_t total,
         std::span<const std::byte> aad,
         const aes_gcm_config& cfg)
        : key(key_data.begin(), key_data.end())
        , config(cfg)
        , total_size(total)
        , is_encrypting(encrypting) {
        metadata.algorithm = encryption_algorithm::aes_256_gcm;
        metadata.original_size = total;

        if (!aad.empty()) {
            metadata.aad.assign(aad.begin(), aad.end());
        }
    }

    impl(std::span<const std::byte> key_data,
         const encryption_metadata& meta,
         const aes_gcm_config& cfg)
        : key(key_data.begin(), key_data.end())
        , metadata(meta)
        , config(cfg)
        , total_size(meta.original_size)
        , is_encrypting(false) {}

    ~impl() {
        if (config.secure_memory && !key.empty()) {
            secure_zero_memory(key.data(), key.size());
        }
    }

    auto initialize() -> result<void> {
        if (!ctx) {
            return unexpected(error(error_code::internal_error, "Failed to create cipher context"));
        }

        const EVP_CIPHER* cipher = EVP_aes_256_gcm();

        if (is_encrypting) {
            // Generate random IV for encryption
            metadata.iv.resize(config.iv_size);
            if (RAND_bytes(reinterpret_cast<unsigned char*>(metadata.iv.data()),
                           static_cast<int>(metadata.iv.size())) != 1) {
                return unexpected(error(error_code::internal_error, "Failed to generate IV"));
            }

            if (EVP_EncryptInit_ex(ctx.get(), cipher, nullptr, nullptr, nullptr) != 1) {
                return unexpected(error(error_code::internal_error, get_openssl_error()));
            }

            if (EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_IVLEN,
                                    static_cast<int>(config.iv_size), nullptr) != 1) {
                return unexpected(error(error_code::internal_error, "Failed to set IV length"));
            }

            if (EVP_EncryptInit_ex(ctx.get(), nullptr, nullptr,
                                   reinterpret_cast<const unsigned char*>(key.data()),
                                   reinterpret_cast<const unsigned char*>(metadata.iv.data())) != 1) {
                return unexpected(error(error_code::internal_error, get_openssl_error()));
            }

            // Process AAD if present
            if (!metadata.aad.empty()) {
                int len = 0;
                if (EVP_EncryptUpdate(ctx.get(), nullptr, &len,
                                      reinterpret_cast<const unsigned char*>(metadata.aad.data()),
                                      static_cast<int>(metadata.aad.size())) != 1) {
                    return unexpected(error(error_code::internal_error, "Failed to process AAD"));
                }
            }
        } else {
            // Decryption
            if (EVP_DecryptInit_ex(ctx.get(), cipher, nullptr, nullptr, nullptr) != 1) {
                return unexpected(error(error_code::internal_error, get_openssl_error()));
            }

            if (EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_IVLEN,
                                    static_cast<int>(metadata.iv.size()), nullptr) != 1) {
                return unexpected(error(error_code::internal_error, "Failed to set IV length"));
            }

            if (EVP_DecryptInit_ex(ctx.get(), nullptr, nullptr,
                                   reinterpret_cast<const unsigned char*>(key.data()),
                                   reinterpret_cast<const unsigned char*>(metadata.iv.data())) != 1) {
                return unexpected(error(error_code::internal_error, get_openssl_error()));
            }

            // Process AAD if present
            if (!metadata.aad.empty()) {
                int len = 0;
                if (EVP_DecryptUpdate(ctx.get(), nullptr, &len,
                                      reinterpret_cast<const unsigned char*>(metadata.aad.data()),
                                      static_cast<int>(metadata.aad.size())) != 1) {
                    return unexpected(error(error_code::internal_error, "Failed to process AAD"));
                }
            }

            // Set expected tag for verification
            if (!metadata.auth_tag.empty()) {
                if (EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_TAG,
                                        static_cast<int>(metadata.auth_tag.size()),
                                        const_cast<std::byte*>(metadata.auth_tag.data())) != 1) {
                    return unexpected(error(error_code::internal_error, "Failed to set auth tag"));
                }
            }
        }

        return {};
    }
};

// ============================================================================
// aes_gcm_stream_context
// ============================================================================

aes_gcm_stream_context::aes_gcm_stream_context(
    std::span<const std::byte> key,
    bool encrypting,
    uint64_t total_size,
    std::span<const std::byte> aad,
    const aes_gcm_config& config)
    : impl_(std::make_unique<impl>(key, encrypting, total_size, aad, config)) {
    impl_->initialize();
}

aes_gcm_stream_context::aes_gcm_stream_context(
    std::span<const std::byte> key,
    const encryption_metadata& metadata,
    const aes_gcm_config& config)
    : impl_(std::make_unique<impl>(key, metadata, config)) {
    impl_->initialize();
}

aes_gcm_stream_context::~aes_gcm_stream_context() = default;

aes_gcm_stream_context::aes_gcm_stream_context(aes_gcm_stream_context&&) noexcept = default;
auto aes_gcm_stream_context::operator=(aes_gcm_stream_context&&) noexcept
    -> aes_gcm_stream_context& = default;

auto aes_gcm_stream_context::process_chunk(
    std::span<const std::byte> input) -> result<std::vector<std::byte>> {
    if (!impl_ || impl_->finalized) {
        return unexpected(error(error_code::internal_error, "Stream context invalid or finalized"));
    }

    std::vector<std::byte> output(input.size() + AES_BLOCK_SIZE);
    int out_len = 0;

    if (impl_->is_encrypting) {
        if (EVP_EncryptUpdate(impl_->ctx.get(),
                              reinterpret_cast<unsigned char*>(output.data()),
                              &out_len,
                              reinterpret_cast<const unsigned char*>(input.data()),
                              static_cast<int>(input.size())) != 1) {
            return unexpected(error(error_code::internal_error, get_openssl_error()));
        }
    } else {
        if (EVP_DecryptUpdate(impl_->ctx.get(),
                              reinterpret_cast<unsigned char*>(output.data()),
                              &out_len,
                              reinterpret_cast<const unsigned char*>(input.data()),
                              static_cast<int>(input.size())) != 1) {
            return unexpected(error(error_code::internal_error, get_openssl_error()));
        }
    }

    output.resize(static_cast<std::size_t>(out_len));
    impl_->bytes_processed += input.size();

    return output;
}

auto aes_gcm_stream_context::finalize() -> result<std::vector<std::byte>> {
    if (!impl_ || impl_->finalized) {
        return unexpected(error(error_code::internal_error, "Stream context invalid or already finalized"));
    }

    std::vector<std::byte> output(AES_BLOCK_SIZE + AES_GCM_TAG_SIZE);
    int out_len = 0;

    if (impl_->is_encrypting) {
        if (EVP_EncryptFinal_ex(impl_->ctx.get(),
                                reinterpret_cast<unsigned char*>(output.data()),
                                &out_len) != 1) {
            return unexpected(error(error_code::internal_error, get_openssl_error()));
        }

        output.resize(static_cast<std::size_t>(out_len));

        // Get authentication tag
        impl_->metadata.auth_tag.resize(impl_->config.tag_size);
        if (EVP_CIPHER_CTX_ctrl(impl_->ctx.get(), EVP_CTRL_GCM_GET_TAG,
                                static_cast<int>(impl_->config.tag_size),
                                impl_->metadata.auth_tag.data()) != 1) {
            return unexpected(error(error_code::internal_error, "Failed to get auth tag"));
        }
    } else {
        if (EVP_DecryptFinal_ex(impl_->ctx.get(),
                                reinterpret_cast<unsigned char*>(output.data()),
                                &out_len) != 1) {
            return unexpected(error(error_code::chunk_checksum_error,
                                   "Authentication failed - data may have been tampered"));
        }
        output.resize(static_cast<std::size_t>(out_len));
    }

    impl_->finalized = true;
    return output;
}

auto aes_gcm_stream_context::get_metadata() const -> encryption_metadata {
    return impl_ ? impl_->metadata : encryption_metadata{};
}

auto aes_gcm_stream_context::bytes_processed() const -> uint64_t {
    return impl_ ? impl_->bytes_processed : 0;
}

auto aes_gcm_stream_context::is_encryption() const -> bool {
    return impl_ ? impl_->is_encrypting : true;
}

// ============================================================================
// aes_gcm_engine::impl
// ============================================================================

struct aes_gcm_engine::impl {
    aes_gcm_config config;
    std::vector<std::byte> key;
    std::atomic<bool> key_set{false};
    std::atomic<encryption_state> current_state{encryption_state::uninitialized};
    mutable std::mutex stats_mutex;
    encryption_statistics stats;
    std::function<void(const encryption_progress&)> progress_callback;
    std::atomic<uint64_t> iv_counter{0};

    mutable std::mutex pool_mutex;
    std::vector<evp_cipher_ctx_wrapper> enc_pool;
    std::vector<evp_cipher_ctx_wrapper> dec_pool;
    uint64_t key_generation{0};

    explicit impl(const aes_gcm_config& cfg) : config(cfg) {}

    ~impl() {
        enc_pool.clear();
        dec_pool.clear();
        if (config.secure_memory && !key.empty()) {
            secure_zero_memory(key.data(), key.size());
        }
    }

    auto lease_enc_ctx(uint64_t& out_gen) -> result<evp_cipher_ctx_wrapper> {
        std::vector<std::byte> key_copy;
        {
            std::lock_guard lock(pool_mutex);
            if (key.empty()) {
                return unexpected(error(error_code::not_initialized, "Key not set"));
            }
            out_gen = key_generation;
            if (!enc_pool.empty()) {
                auto ctx = std::move(enc_pool.back());
                enc_pool.pop_back();
                return ctx;
            }
            key_copy = key;
        }

        evp_cipher_ctx_wrapper ctx;
        bool ok = ctx &&
            EVP_EncryptInit_ex(ctx.get(), EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1 &&
            EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_IVLEN,
                                static_cast<int>(config.iv_size), nullptr) == 1 &&
            EVP_EncryptInit_ex(ctx.get(), nullptr, nullptr,
                               reinterpret_cast<const unsigned char*>(key_copy.data()),
                               nullptr) == 1;
        if (config.secure_memory && !key_copy.empty()) {
            secure_zero_memory(key_copy.data(), key_copy.size());
        }
        if (!ok) {
            return unexpected(error(error_code::internal_error, get_openssl_error()));
        }
        return ctx;
    }

    void return_enc_ctx(evp_cipher_ctx_wrapper ctx, uint64_t gen) {
        if (!ctx) return;
        std::lock_guard lock(pool_mutex);
        if (gen == key_generation && enc_pool.size() < 64) {
            enc_pool.push_back(std::move(ctx));
        }
    }

    auto lease_dec_ctx(std::size_t iv_len, uint64_t& out_gen, bool& out_poolable)
        -> result<evp_cipher_ctx_wrapper> {
        std::vector<std::byte> key_copy;
        out_poolable = (iv_len == config.iv_size);
        {
            std::lock_guard lock(pool_mutex);
            if (key.empty()) {
                return unexpected(error(error_code::not_initialized, "Key not set"));
            }
            out_gen = key_generation;
            if (out_poolable && !dec_pool.empty()) {
                auto ctx = std::move(dec_pool.back());
                dec_pool.pop_back();
                return ctx;
            }
            key_copy = key;
        }

        evp_cipher_ctx_wrapper ctx;
        bool ok = ctx &&
            EVP_DecryptInit_ex(ctx.get(), EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1 &&
            EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_IVLEN,
                                static_cast<int>(iv_len), nullptr) == 1 &&
            EVP_DecryptInit_ex(ctx.get(), nullptr, nullptr,
                               reinterpret_cast<const unsigned char*>(key_copy.data()),
                               nullptr) == 1;
        if (config.secure_memory && !key_copy.empty()) {
            secure_zero_memory(key_copy.data(), key_copy.size());
        }
        if (!ok) {
            return unexpected(error(error_code::internal_error, get_openssl_error()));
        }
        return ctx;
    }

    void return_dec_ctx(evp_cipher_ctx_wrapper ctx, uint64_t gen, bool poolable) {
        if (!ctx || !poolable) return;
        std::lock_guard lock(pool_mutex);
        if (gen == key_generation && dec_pool.size() < 64) {
            dec_pool.push_back(std::move(ctx));
        }
    }

    auto generate_counter_iv_into(std::byte* dst, std::size_t len) -> bool {
        if (len == 0) return false;
        const std::size_t rand_len = len >= 12 ? 8 : len;
        if (RAND_bytes(reinterpret_cast<unsigned char*>(dst), static_cast<int>(rand_len)) != 1) {
            return false;
        }
        if (len >= 12) {
            const uint64_t counter = iv_counter.fetch_add(1, std::memory_order_relaxed);
            std::memcpy(dst + 8, &counter, 4);
            if (len > 12) {
                std::memset(dst + 12, 0, len - 12);
            }
        }
        return true;
    }

    auto generate_counter_iv() -> std::vector<std::byte> {
        std::vector<std::byte> iv(config.iv_size);
        if (!generate_counter_iv_into(iv.data(), iv.size())) {
            return {};
        }
        return iv;
    }

    auto derive_chunk_iv(uint64_t chunk_index) -> std::vector<std::byte> {
        std::vector<std::byte> iv(config.iv_size);

        // Generate base IV from random bytes + chunk index
        if (RAND_bytes(reinterpret_cast<unsigned char*>(iv.data()),
                       static_cast<int>(config.iv_size - 4)) != 1) {
            return {};
        }

        // Embed chunk index in last 4 bytes
        if (iv.size() >= 12) {
            uint32_t idx = static_cast<uint32_t>(chunk_index);
            std::memcpy(iv.data() + iv.size() - 4, &idx, 4);
        }

        return iv;
    }

    void update_stats_encrypt(uint64_t bytes, std::chrono::microseconds duration) {
        std::lock_guard<std::mutex> lock(stats_mutex);
        stats.bytes_encrypted += bytes;
        stats.encryption_ops++;
        stats.total_encrypt_time += duration;
    }

    void update_stats_decrypt(uint64_t bytes, std::chrono::microseconds duration) {
        std::lock_guard<std::mutex> lock(stats_mutex);
        stats.bytes_decrypted += bytes;
        stats.decryption_ops++;
        stats.total_decrypt_time += duration;
    }

    void increment_errors() {
        std::lock_guard<std::mutex> lock(stats_mutex);
        stats.errors++;
    }

    auto encrypt_with_iv(
        std::span<const std::byte> plaintext,
        std::span<const std::byte> aad,
        std::span<const std::byte> iv,
        std::byte* ciphertext_out,
        std::size_t& out_ciphertext_len,
        std::byte* tag_out) -> result<void> {
        uint64_t gen = 0;
        auto ctx_res = lease_enc_ctx(gen);
        if (!ctx_res) {
            increment_errors();
            current_state = encryption_state::error;
            return unexpected(ctx_res.error());
        }
        auto ctx = std::move(ctx_res.value());

        if (EVP_EncryptInit_ex(ctx.get(), nullptr, nullptr, nullptr,
                               reinterpret_cast<const unsigned char*>(iv.data())) != 1) {
            increment_errors();
            current_state = encryption_state::error;
            return unexpected(error(error_code::internal_error, get_openssl_error()));
        }

        if (!aad.empty()) {
            int len = 0;
            if (EVP_EncryptUpdate(ctx.get(), nullptr, &len,
                                  reinterpret_cast<const unsigned char*>(aad.data()),
                                  static_cast<int>(aad.size())) != 1) {
                increment_errors();
                current_state = encryption_state::error;
                return unexpected(error(error_code::internal_error, "Failed to process AAD"));
            }
        }

        int out_len = 0;
        if (!plaintext.empty() &&
            EVP_EncryptUpdate(ctx.get(),
                              reinterpret_cast<unsigned char*>(ciphertext_out),
                              &out_len,
                              reinterpret_cast<const unsigned char*>(plaintext.data()),
                              static_cast<int>(plaintext.size())) != 1) {
            increment_errors();
            current_state = encryption_state::error;
            return unexpected(error(error_code::internal_error, get_openssl_error()));
        }

        int final_len = 0;
        if (EVP_EncryptFinal_ex(ctx.get(),
                                reinterpret_cast<unsigned char*>(ciphertext_out) + out_len,
                                &final_len) != 1) {
            increment_errors();
            current_state = encryption_state::error;
            return unexpected(error(error_code::internal_error, get_openssl_error()));
        }
        out_ciphertext_len = static_cast<std::size_t>(out_len + final_len);

        if (EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_GET_TAG,
                                static_cast<int>(config.tag_size),
                                tag_out) != 1) {
            increment_errors();
            current_state = encryption_state::error;
            return unexpected(error(error_code::internal_error, "Failed to get auth tag"));
        }

        return_enc_ctx(std::move(ctx), gen);
        return {};
    }

    auto decrypt_raw(
        std::span<const std::byte> ciphertext,
        std::span<const std::byte> iv,
        std::span<const std::byte> tag,
        std::span<const std::byte> aad,
        std::byte* plaintext_out,
        std::size_t& out_plaintext_len) -> result<void> {
        if (iv.empty()) {
            increment_errors();
            current_state = encryption_state::error;
            return unexpected(error(error_code::invalid_configuration, "Invalid IV length"));
        }

        uint64_t gen = 0;
        bool poolable = false;
        auto ctx_res = lease_dec_ctx(iv.size(), gen, poolable);
        if (!ctx_res) {
            increment_errors();
            current_state = encryption_state::error;
            return unexpected(ctx_res.error());
        }
        auto ctx = std::move(ctx_res.value());

        if (EVP_DecryptInit_ex(ctx.get(), nullptr, nullptr, nullptr,
                               reinterpret_cast<const unsigned char*>(iv.data())) != 1) {
            increment_errors();
            current_state = encryption_state::error;
            return unexpected(error(error_code::internal_error, get_openssl_error()));
        }

        if (!aad.empty()) {
            int len = 0;
            if (EVP_DecryptUpdate(ctx.get(), nullptr, &len,
                                  reinterpret_cast<const unsigned char*>(aad.data()),
                                  static_cast<int>(aad.size())) != 1) {
                increment_errors();
                current_state = encryption_state::error;
                return unexpected(error(error_code::internal_error, "Failed to process AAD"));
            }
        }

        int out_len = 0;
        if (!ciphertext.empty() &&
            EVP_DecryptUpdate(ctx.get(),
                              reinterpret_cast<unsigned char*>(plaintext_out),
                              &out_len,
                              reinterpret_cast<const unsigned char*>(ciphertext.data()),
                              static_cast<int>(ciphertext.size())) != 1) {
            increment_errors();
            current_state = encryption_state::error;
            return unexpected(error(error_code::internal_error, get_openssl_error()));
        }

        if (!tag.empty()) {
            if (EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_TAG,
                                    static_cast<int>(tag.size()),
                                    const_cast<std::byte*>(tag.data())) != 1) {
                increment_errors();
                current_state = encryption_state::error;
                return unexpected(error(error_code::internal_error, "Failed to set auth tag"));
            }
        }

        int final_len = 0;
        if (EVP_DecryptFinal_ex(ctx.get(),
                                reinterpret_cast<unsigned char*>(plaintext_out) + out_len,
                                &final_len) != 1) {
            increment_errors();
            current_state = encryption_state::error;
            return unexpected(error(error_code::chunk_checksum_error,
                                   "Authentication failed - data may have been tampered"));
        }

        out_plaintext_len = static_cast<std::size_t>(out_len + final_len);
        return_dec_ctx(std::move(ctx), gen, poolable);
        return {};
    }
};

// ============================================================================
// aes_gcm_engine
// ============================================================================

aes_gcm_engine::aes_gcm_engine(const aes_gcm_config& config)
    : impl_(std::make_unique<impl>(config)) {}

aes_gcm_engine::~aes_gcm_engine() = default;

aes_gcm_engine::aes_gcm_engine(aes_gcm_engine&&) noexcept = default;
auto aes_gcm_engine::operator=(aes_gcm_engine&&) noexcept -> aes_gcm_engine& = default;

auto aes_gcm_engine::create(const aes_gcm_config& config) -> std::unique_ptr<aes_gcm_engine> {
    return std::unique_ptr<aes_gcm_engine>(new aes_gcm_engine(config));
}

auto aes_gcm_engine::algorithm() const -> encryption_algorithm {
    return encryption_algorithm::aes_256_gcm;
}

auto aes_gcm_engine::algorithm_name() const -> std::string_view {
    return "aes-256-gcm";
}

auto aes_gcm_engine::set_key(std::span<const std::byte> key) -> result<void> {
    if (key.size() != AES_256_KEY_SIZE) {
        return unexpected(error(error_code::invalid_configuration,
                               "Invalid key size: expected 32 bytes"));
    }

    {
        std::lock_guard lock(impl_->pool_mutex);
        impl_->enc_pool.clear();
        impl_->dec_pool.clear();
        ++impl_->key_generation;
        if (impl_->config.secure_memory && !impl_->key.empty()) {
            secure_zero_memory(impl_->key.data(), impl_->key.size());
        }
        impl_->key.assign(key.begin(), key.end());
        impl_->key_set.store(true, std::memory_order_release);
    }
    impl_->current_state = encryption_state::ready;
    return {};
}

auto aes_gcm_engine::set_key(const derived_key& derived) -> result<void> {
    return set_key(std::span<const std::byte>(derived.key));
}

auto aes_gcm_engine::has_key() const -> bool {
    return impl_->key_set.load(std::memory_order_acquire);
}

void aes_gcm_engine::clear_key() {
    {
        std::lock_guard lock(impl_->pool_mutex);
        impl_->enc_pool.clear();
        impl_->dec_pool.clear();
        ++impl_->key_generation;
        if (impl_->config.secure_memory && !impl_->key.empty()) {
            secure_zero_memory(impl_->key.data(), impl_->key.size());
        }
        impl_->key.clear();
        impl_->key_set.store(false, std::memory_order_release);
    }
    impl_->current_state = encryption_state::uninitialized;
}

auto aes_gcm_engine::key_size() const -> std::size_t {
    return AES_256_KEY_SIZE;
}

auto aes_gcm_engine::encrypt(
    std::span<const std::byte> plaintext,
    std::span<const std::byte> aad) -> result<encryption_result> {
    if (!has_key()) {
        return unexpected(error(error_code::not_initialized, "Key not set"));
    }

    auto start_time = std::chrono::steady_clock::now();
    impl_->current_state = encryption_state::processing;

    encryption_result result;
    result.metadata.algorithm = encryption_algorithm::aes_256_gcm;
    result.metadata.original_size = plaintext.size();

    result.metadata.iv = impl_->generate_counter_iv();
    if (result.metadata.iv.empty()) {
        impl_->increment_errors();
        impl_->current_state = encryption_state::error;
        return unexpected(error(error_code::internal_error, "Failed to generate IV"));
    }

    if (!aad.empty()) {
        result.metadata.aad.assign(aad.begin(), aad.end());
    }

    result.ciphertext.resize(plaintext.size() + AES_BLOCK_SIZE);
    result.metadata.auth_tag.resize(impl_->config.tag_size);

    std::size_t ct_len = 0;
    auto status = impl_->encrypt_with_iv(
        plaintext, aad, result.metadata.iv,
        result.ciphertext.data(), ct_len, result.metadata.auth_tag.data());
    if (!status) {
        return unexpected(status.error());
    }
    result.ciphertext.resize(ct_len);

    auto end_time = std::chrono::steady_clock::now();
    auto duration = std::chrono::duration_cast<std::chrono::microseconds>(end_time - start_time);
    impl_->update_stats_encrypt(plaintext.size(), duration);
    impl_->current_state = encryption_state::ready;

    return result;
}

auto aes_gcm_engine::decrypt(
    std::span<const std::byte> ciphertext,
    const encryption_metadata& metadata) -> result<decryption_result> {
    if (!has_key()) {
        return unexpected(error(error_code::not_initialized, "Key not set"));
    }

    auto start_time = std::chrono::steady_clock::now();
    impl_->current_state = encryption_state::processing;

    decryption_result result;
    result.plaintext.resize(ciphertext.size() + AES_BLOCK_SIZE);
    std::size_t pt_len = 0;

    auto status = impl_->decrypt_raw(
        ciphertext, metadata.iv, metadata.auth_tag, metadata.aad,
        result.plaintext.data(), pt_len);
    if (!status) {
        return unexpected(status.error());
    }

    result.plaintext.resize(pt_len);
    result.original_size = metadata.original_size;

    auto end_time = std::chrono::steady_clock::now();
    auto duration = std::chrono::duration_cast<std::chrono::microseconds>(end_time - start_time);
    impl_->update_stats_decrypt(ciphertext.size(), duration);
    impl_->current_state = encryption_state::ready;

    return result;
}

auto aes_gcm_engine::encrypt_async(
    std::span<const std::byte> plaintext,
    std::span<const std::byte> aad) -> std::future<result<encryption_result>> {
    // Copy data for async operation
    std::vector<std::byte> plaintext_copy(plaintext.begin(), plaintext.end());
    std::vector<std::byte> aad_copy(aad.begin(), aad.end());

    return std::async(std::launch::async, [this, pt = std::move(plaintext_copy),
                                           ad = std::move(aad_copy)]() {
        return this->encrypt(std::span<const std::byte>(pt), std::span<const std::byte>(ad));
    });
}

auto aes_gcm_engine::decrypt_async(
    std::span<const std::byte> ciphertext,
    const encryption_metadata& metadata) -> std::future<result<decryption_result>> {
    // Copy data for async operation
    std::vector<std::byte> ciphertext_copy(ciphertext.begin(), ciphertext.end());
    encryption_metadata metadata_copy = metadata;

    return std::async(std::launch::async, [this, ct = std::move(ciphertext_copy),
                                           meta = std::move(metadata_copy)]() {
        return this->decrypt(std::span<const std::byte>(ct), meta);
    });
}

auto aes_gcm_engine::create_encrypt_stream(
    uint64_t total_size,
    std::span<const std::byte> aad) -> std::unique_ptr<encryption_stream_context> {
    if (!has_key()) {
        return nullptr;
    }

    return std::unique_ptr<encryption_stream_context>(
        new aes_gcm_stream_context(
            std::span<const std::byte>(impl_->key),
            true,
            total_size,
            aad,
            impl_->config));
}

auto aes_gcm_engine::create_decrypt_stream(
    const encryption_metadata& metadata) -> std::unique_ptr<encryption_stream_context> {
    if (!has_key()) {
        return nullptr;
    }

    return std::unique_ptr<encryption_stream_context>(
        new aes_gcm_stream_context(
            std::span<const std::byte>(impl_->key),
            metadata,
            impl_->config));
}

auto aes_gcm_engine::encrypt_chunk(
    std::span<const std::byte> chunk_data,
    uint64_t chunk_index) -> result<encryption_result> {
    if (!has_key()) {
        return unexpected(error(error_code::not_initialized, "Key not set"));
    }

    auto start_time = std::chrono::steady_clock::now();
    impl_->current_state = encryption_state::processing;

    encryption_result result;
    result.metadata.algorithm = encryption_algorithm::aes_256_gcm;
    result.metadata.original_size = chunk_data.size();

    result.metadata.iv = impl_->derive_chunk_iv(chunk_index);
    if (result.metadata.iv.empty()) {
        impl_->increment_errors();
        impl_->current_state = encryption_state::error;
        return unexpected(error(error_code::internal_error, "Failed to generate chunk IV"));
    }

    result.ciphertext.resize(chunk_data.size() + AES_BLOCK_SIZE);
    result.metadata.auth_tag.resize(impl_->config.tag_size);

    std::size_t ct_len = 0;
    auto status = impl_->encrypt_with_iv(
        chunk_data, {}, result.metadata.iv,
        result.ciphertext.data(), ct_len, result.metadata.auth_tag.data());
    if (!status) {
        return unexpected(status.error());
    }
    result.ciphertext.resize(ct_len);

    auto end_time = std::chrono::steady_clock::now();
    auto duration = std::chrono::duration_cast<std::chrono::microseconds>(end_time - start_time);
    impl_->update_stats_encrypt(chunk_data.size(), duration);
    impl_->current_state = encryption_state::ready;

    return result;
}

auto aes_gcm_engine::decrypt_chunk(
    std::span<const std::byte> encrypted_chunk,
    const encryption_metadata& metadata,
    [[maybe_unused]] uint64_t chunk_index) -> result<decryption_result> {
    return decrypt(encrypted_chunk, metadata);
}

auto aes_gcm_engine::seal_chunk(
    std::span<const std::byte> plaintext,
    std::span<const std::byte> aad) -> result<std::vector<std::byte>> {
    if (!has_key()) {
        return unexpected(error(error_code::not_initialized, "Key not set"));
    }

    auto start_time = std::chrono::steady_clock::now();
    impl_->current_state = encryption_state::processing;

    const std::size_t iv_len = impl_->config.iv_size;
    const std::size_t tag_len = impl_->config.tag_size;
    std::vector<std::byte> sealed(iv_len + tag_len + plaintext.size() + AES_BLOCK_SIZE);

    if (!impl_->generate_counter_iv_into(sealed.data(), iv_len)) {
        impl_->increment_errors();
        impl_->current_state = encryption_state::error;
        return unexpected(error(error_code::internal_error, "Failed to generate IV"));
    }

    std::size_t ct_len = 0;
    auto status = impl_->encrypt_with_iv(
        plaintext, aad,
        std::span<const std::byte>(sealed.data(), iv_len),
        sealed.data() + iv_len + tag_len,
        ct_len,
        sealed.data() + iv_len);
    if (!status) {
        return unexpected(status.error());
    }

    sealed.resize(iv_len + tag_len + ct_len);

    auto end_time = std::chrono::steady_clock::now();
    auto duration = std::chrono::duration_cast<std::chrono::microseconds>(end_time - start_time);
    impl_->update_stats_encrypt(plaintext.size(), duration);
    impl_->current_state = encryption_state::ready;

    return sealed;
}

auto aes_gcm_engine::open_chunk(
    std::span<const std::byte> sealed,
    std::span<const std::byte> aad) -> result<std::vector<std::byte>> {
    if (!has_key()) {
        return unexpected(error(error_code::not_initialized, "Key not set"));
    }

    const std::size_t iv_len = impl_->config.iv_size;
    const std::size_t tag_len = impl_->config.tag_size;
    if (sealed.size() < iv_len + tag_len) {
        return unexpected(error(error_code::invalid_configuration, "Malformed sealed chunk"));
    }

    auto start_time = std::chrono::steady_clock::now();
    impl_->current_state = encryption_state::processing;

    const auto ct_span = sealed.subspan(iv_len + tag_len);
    std::vector<std::byte> plaintext(ct_span.size() + AES_BLOCK_SIZE);
    std::size_t pt_len = 0;

    auto status = impl_->decrypt_raw(
        ct_span,
        sealed.subspan(0, iv_len),
        sealed.subspan(iv_len, tag_len),
        aad,
        plaintext.data(),
        pt_len);
    if (!status) {
        return unexpected(status.error());
    }

    plaintext.resize(pt_len);

    auto end_time = std::chrono::steady_clock::now();
    auto duration = std::chrono::duration_cast<std::chrono::microseconds>(end_time - start_time);
    impl_->update_stats_decrypt(ct_span.size(), duration);
    impl_->current_state = encryption_state::ready;

    return plaintext;
}

auto aes_gcm_engine::state() const -> encryption_state {
    return impl_->current_state.load();
}

auto aes_gcm_engine::get_statistics() const -> encryption_statistics {
    std::lock_guard<std::mutex> lock(impl_->stats_mutex);
    return impl_->stats;
}

void aes_gcm_engine::reset_statistics() {
    std::lock_guard<std::mutex> lock(impl_->stats_mutex);
    impl_->stats = encryption_statistics{};
}

auto aes_gcm_engine::config() const -> const encryption_config& {
    return impl_->config;
}

void aes_gcm_engine::on_progress(
    std::function<void(const encryption_progress&)> callback) {
    impl_->progress_callback = std::move(callback);
}

auto aes_gcm_engine::generate_iv() -> result<std::vector<std::byte>> {
    auto iv = impl_->generate_counter_iv();
    if (iv.empty()) {
        return unexpected(error(error_code::internal_error, "Failed to generate IV"));
    }
    return iv;
}

auto aes_gcm_engine::verify_tag(
    std::span<const std::byte> ciphertext,
    const encryption_metadata& metadata) -> bool {
    auto result = decrypt(ciphertext, metadata);
    return result.has_value();
}

auto aes_gcm_engine::iv_size() const -> std::size_t {
    return impl_->config.iv_size;
}

auto aes_gcm_engine::tag_size() const -> std::size_t {
    return impl_->config.tag_size;
}

auto aes_gcm_engine::calculate_ciphertext_size(std::size_t plaintext_size) const -> std::size_t {
    // AES-GCM ciphertext is same size as plaintext (no padding)
    return plaintext_size;
}

}  // namespace kcenon::file_transfer

#endif  // FILE_TRANS_ENABLE_ENCRYPTION
