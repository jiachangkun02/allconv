#pragma once

#include "transport/rtc.hpp"

namespace meili::transport::testing_detail {

// One 20 ms Opus silence packet. Use the full RTP clock even when the low
// sixteen bits of the sequence number wrap.
inline RtcBytes opus_packet(unsigned sequence, std::uint32_t timestamp,
                            std::uint32_t ssrc = 101, unsigned pt_and_marker = 111) {
    return {std::byte{0x80}, std::byte(pt_and_marker), std::byte(sequence >> 8), std::byte(sequence),
            std::byte(timestamp >> 24), std::byte(timestamp >> 16), std::byte(timestamp >> 8), std::byte(timestamp),
            std::byte(ssrc >> 24), std::byte(ssrc >> 16), std::byte(ssrc >> 8), std::byte(ssrc),
            std::byte{0xf8}, std::byte{0xff}, std::byte{0xfe}};
}
} // namespace meili::transport::testing_detail
