#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>

namespace cyber_bci {

/// Compact binary wire format for 20 ms binned spike-count telemetry frames.
///
/// Layout (all multi-byte integers are little-endian):
///   [0..1]   Magic bytes        (0xCB, 0x01)
///   [2]      Protocol version   (1)
///   [3]      Flags              (bit 0 reserved for Phase 2 AEAD encryption)
///   [4..7]   Sequence number    (monotonic uint32, enables replay protection)
///   [8..11]  Timestamp (us)     (frame start timestamp)
///   [12..13] Channel count      (uint16)
///   [14..N]  Packed payload     (4-bit saturating spike count [0..15] per channel)
///   [N+1..2] CRC-16/CCITT-FALSE (integrity check over header + payload)
struct TelemetryHeader {
    static constexpr std::uint8_t kMagic0 = 0xCB;
    static constexpr std::uint8_t kMagic1 = 0x01;
    static constexpr std::uint8_t kProtocolVersion = 1;
    static constexpr std::uint8_t kFlagEncrypted = 0x01;

    static constexpr std::size_t kHeaderSize = 14;
    static constexpr std::size_t kCrcSize = 2;

    std::uint8_t version{kProtocolVersion};
    std::uint8_t flags{0};
    std::uint32_t sequence_number{0};
    std::uint32_t timestamp_us{0};
    std::uint16_t num_channels{0};
};

enum class DecodeError : std::uint8_t {
    kOk = 0,
    kBufferTooSmall,
    kBadMagic,
    kUnsupportedVersion,
    kLengthMismatch,
    kCrcMismatch,
    kOutputTooSmall,
};

constexpr std::size_t telemetry_payload_size(std::size_t num_channels) noexcept {
    return (num_channels + 1) / 2;
}

constexpr std::size_t telemetry_packet_size(std::size_t num_channels) noexcept {
    return TelemetryHeader::kHeaderSize + telemetry_payload_size(num_channels) +
           TelemetryHeader::kCrcSize;
}

/// CRC-16/CCITT-FALSE (poly 0x1021, init 0xFFFF). Zero lookup-table overhead.
inline std::uint16_t crc16_ccitt(std::span<const std::uint8_t> data) noexcept {
    std::uint16_t crc = 0xFFFF;
    for (std::uint8_t byte : data) {
        crc ^= static_cast<std::uint16_t>(byte) << 8;
        for (int bit = 0; bit < 8; ++bit) {
            if ((crc & 0x8000U) != 0U) {
                crc = static_cast<std::uint16_t>((crc << 1) ^ 0x1021U);
            } else {
                crc = static_cast<std::uint16_t>(crc << 1);
            }
        }
    }
    return crc;
}

namespace detail {

inline void write_u16_le(std::span<std::uint8_t> dst, std::size_t offset,
                         std::uint16_t value) noexcept {
    dst[offset] = static_cast<std::uint8_t>(value & 0xFFU);
    dst[offset + 1] = static_cast<std::uint8_t>((value >> 8) & 0xFFU);
}

inline void write_u32_le(std::span<std::uint8_t> dst, std::size_t offset,
                         std::uint32_t value) noexcept {
    dst[offset] = static_cast<std::uint8_t>(value & 0xFFU);
    dst[offset + 1] = static_cast<std::uint8_t>((value >> 8) & 0xFFU);
    dst[offset + 2] = static_cast<std::uint8_t>((value >> 16) & 0xFFU);
    dst[offset + 3] = static_cast<std::uint8_t>((value >> 24) & 0xFFU);
}

inline std::uint16_t read_u16_le(std::span<const std::uint8_t> src,
                                 std::size_t offset) noexcept {
    return static_cast<std::uint16_t>(src[offset]) |
           static_cast<std::uint16_t>(static_cast<std::uint16_t>(src[offset + 1]) << 8);
}

inline std::uint32_t read_u32_le(std::span<const std::uint8_t> src,
                                 std::size_t offset) noexcept {
    return static_cast<std::uint32_t>(src[offset]) |
           (static_cast<std::uint32_t>(src[offset + 1]) << 8) |
           (static_cast<std::uint32_t>(src[offset + 2]) << 16) |
           (static_cast<std::uint32_t>(src[offset + 3]) << 24);
}

}  // namespace detail

/// Encode per-channel spike counts into a compact bit-packed binary packet.
/// Counts > 15 saturate at 15 (equivalent to 750 Hz in a 20 ms bin).
/// Returns total bytes written, or 0 if out_buffer is too small.
inline std::size_t encode_telemetry_packet(const TelemetryHeader& header,
                                           std::span<const std::uint8_t> spike_counts,
                                           std::span<std::uint8_t> out_buffer) noexcept {
    const std::size_t n_ch = spike_counts.size();
    const std::size_t total_size = telemetry_packet_size(n_ch);
    if (out_buffer.size() < total_size || n_ch > 0xFFFFU) {
        return 0;
    }

    out_buffer[0] = TelemetryHeader::kMagic0;
    out_buffer[1] = TelemetryHeader::kMagic1;
    out_buffer[2] = header.version;
    out_buffer[3] = header.flags;
    detail::write_u32_le(out_buffer, 4, header.sequence_number);
    detail::write_u32_le(out_buffer, 8, header.timestamp_us);
    detail::write_u16_le(out_buffer, 12, static_cast<std::uint16_t>(n_ch));

    // Bit-pack two 4-bit saturating spike counts per payload byte.
    const std::size_t payload_offset = TelemetryHeader::kHeaderSize;
    const std::size_t payload_bytes = telemetry_payload_size(n_ch);
    for (std::size_t byte_idx = 0; byte_idx < payload_bytes; ++byte_idx) {
        const std::size_t ch_even = byte_idx * 2;
        const std::size_t ch_odd = ch_even + 1;
        const std::uint8_t lo = std::min<std::uint8_t>(spike_counts[ch_even], 15U);
        const std::uint8_t hi =
            (ch_odd < n_ch) ? std::min<std::uint8_t>(spike_counts[ch_odd], 15U) : 0U;
        out_buffer[payload_offset + byte_idx] = static_cast<std::uint8_t>(lo | (hi << 4));
    }

    const std::size_t crc_offset = payload_offset + payload_bytes;
    const std::uint16_t crc = crc16_ccitt(out_buffer.subspan(0, crc_offset));
    detail::write_u16_le(out_buffer, crc_offset, crc);

    return total_size;
}

/// Decode and validate a binary telemetry packet into caller-provided storage.
inline DecodeError decode_telemetry_packet(std::span<const std::uint8_t> packet,
                                           TelemetryHeader& out_header,
                                           std::span<std::uint8_t> out_spike_counts) noexcept {
    if (packet.size() < TelemetryHeader::kHeaderSize + TelemetryHeader::kCrcSize) {
        return DecodeError::kBufferTooSmall;
    }
    if (packet[0] != TelemetryHeader::kMagic0 || packet[1] != TelemetryHeader::kMagic1) {
        return DecodeError::kBadMagic;
    }
    if (packet[2] != TelemetryHeader::kProtocolVersion) {
        return DecodeError::kUnsupportedVersion;
    }

    const std::uint16_t n_ch = detail::read_u16_le(packet, 12);
    const std::size_t expected_size = telemetry_packet_size(n_ch);
    if (packet.size() != expected_size) {
        return DecodeError::kLengthMismatch;
    }

    const std::size_t crc_offset = expected_size - TelemetryHeader::kCrcSize;
    const std::uint16_t expected_crc = crc16_ccitt(packet.subspan(0, crc_offset));
    const std::uint16_t actual_crc = detail::read_u16_le(packet, crc_offset);
    if (expected_crc != actual_crc) {
        return DecodeError::kCrcMismatch;
    }

    if (out_spike_counts.size() < n_ch) {
        return DecodeError::kOutputTooSmall;
    }

    out_header.version = packet[2];
    out_header.flags = packet[3];
    out_header.sequence_number = detail::read_u32_le(packet, 4);
    out_header.timestamp_us = detail::read_u32_le(packet, 8);
    out_header.num_channels = n_ch;

    const std::size_t payload_offset = TelemetryHeader::kHeaderSize;
    for (std::size_t ch = 0; ch < n_ch; ++ch) {
        const std::uint8_t packed = packet[payload_offset + (ch / 2)];
        out_spike_counts[ch] =
            ((ch & 1U) == 0U) ? static_cast<std::uint8_t>(packed & 0x0FU)
                              : static_cast<std::uint8_t>((packed >> 4) & 0x0FU);
    }

    return DecodeError::kOk;
}

}  // namespace cyber_bci
