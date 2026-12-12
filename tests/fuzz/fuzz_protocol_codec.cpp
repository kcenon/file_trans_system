/**
 * @file fuzz_protocol_codec.cpp
 * @brief libFuzzer target for file_trans_system wire protocol frame and message decoding
 */

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include <kcenon/file_transfer/core/protocol_codec.h>

using namespace kcenon::file_transfer;
using namespace kcenon::file_transfer::wire;

namespace {

void fuzz_message_payload(uint8_t selector, std::span<const uint8_t> payload) {
    switch (selector % 24) {
        case 0: (void)decode<msg_connect>(payload); break;
        case 1: (void)decode<msg_connect_ack>(payload); break;
        case 2: (void)decode<msg_heartbeat>(payload); break;
        case 3: (void)decode<msg_disconnect>(payload); break;
        case 4: (void)decode<msg_upload_request>(payload); break;
        case 5: (void)decode<msg_upload_accept>(payload); break;
        case 6: (void)decode<msg_upload_reject>(payload); break;
        case 7: (void)decode<msg_upload_complete>(payload); break;
        case 8: (void)decode<msg_upload_ack>(payload); break;
        case 9: (void)decode<msg_download_request>(payload); break;
        case 10: (void)decode<msg_download_accept>(payload); break;
        case 11: (void)decode<msg_download_reject>(payload); break;
        case 12: (void)decode<msg_download_complete>(payload); break;
        case 13: (void)decode<msg_download_ack>(payload); break;
        case 14: (void)decode<msg_list_request>(payload); break;
        case 15: (void)decode<msg_list_response>(payload); break;
        case 16: (void)decode<msg_chunk_ack>(payload); break;
        case 17: (void)decode<msg_chunk_nack>(payload); break;
        case 18: (void)decode<msg_transfer_cancel>(payload); break;
        case 19: (void)decode<msg_transfer_pause>(payload); break;
        case 20: (void)decode<msg_transfer_resume>(payload); break;
        case 21: (void)decode<msg_resume_request>(payload); break;
        case 22: (void)decode<msg_resume_response>(payload); break;
        case 23: (void)decode<msg_error>(payload); break;
    }
    (void)decode<chunk>(payload);
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    std::span<const uint8_t> input(data, size);

    // 1. Direct single-frame decoding
    auto frame_res = decode_frame(input);
    if (frame_res.has_value()) {
        fuzz_message_payload(
            static_cast<uint8_t>(frame_res.value().type), frame_res.value().payload);
    }

    // 2. Streaming decoder (full buffer + split-fragment delivery)
    {
        stream_decoder decoder(64 * 1024);
        (void)decoder.feed(input);
    }
    if (size >= 2) {
        stream_decoder split_decoder(64 * 1024);
        const size_t split = (data[0] % (size - 1)) + 1;
        (void)split_decoder.feed(input.first(split));
        (void)split_decoder.feed(input.subspan(split));
    }

    // 3. Direct payload decoding (bypasses frame checksum so fuzzer explores all wire structs)
    if (size >= 1) {
        fuzz_message_payload(data[0], input.subspan(1));
    }

    return 0;
}
