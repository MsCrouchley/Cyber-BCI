#pragma once

#include <cstdint>
#include <span>

#include "cyber_bci/packet_encoder.hpp"

namespace cyber_bci {

enum class LinkVerdict : std::uint8_t {
    kAccepted = 0,
    kRejectedIntegrity,  ///< Failed decode (bad magic, version, length, or CRC)
    kRejectedReplay,     ///< Valid CRC but sequence number not newer than last accepted
};

/// Host-side receiver for the telemetry link. Runs on the host, not the implant.
///
/// Validates each arriving packet, rejects anything whose sequence number is not
/// strictly newer than the last accepted frame (replay / duplicate defense), and
/// counts sequence gaps, which is how the host learns that frames went missing.
///
/// Limitation, on purpose: CRC-16 only detects accidental corruption. An
/// attacker can forge a packet with a valid CRC and a future sequence number,
/// and this monitor will accept it. Closing that gap is the job of the Phase 2
/// AEAD layer. The 32-bit counter also wraps after ~2.7 years at 50 Hz, which
/// Phase 2 must handle before it is used as a nonce.
class LinkMonitor {
public:
    struct Stats {
        std::uint64_t packets_received{0};   ///< Every arrival, valid or not
        std::uint64_t packets_accepted{0};
        std::uint64_t crc_failures{0};
        std::uint64_t other_decode_errors{0};  ///< Bad magic / version / length
        std::uint64_t replay_rejections{0};
        std::uint64_t sequence_gaps{0};    ///< Number of gap events
        std::uint64_t frames_missing{0};   ///< Total sequence numbers never accepted
    };

    void reset() noexcept {
        stats_ = Stats{};
        expected_next_seq_ = 0;
    }

    /// Validates one received packet. On kAccepted, `out_header` and
    /// `out_spike_counts` hold the decoded frame.
    [[nodiscard]] LinkVerdict on_packet(std::span<const std::uint8_t> packet,
                                        TelemetryHeader& out_header,
                                        std::span<std::uint8_t> out_spike_counts) noexcept {
        ++stats_.packets_received;

        const DecodeError err = decode_telemetry_packet(packet, out_header, out_spike_counts);
        if (err != DecodeError::kOk) {
            if (err == DecodeError::kCrcMismatch) {
                ++stats_.crc_failures;
            } else {
                ++stats_.other_decode_errors;
            }
            return LinkVerdict::kRejectedIntegrity;
        }

        const std::uint32_t seq = out_header.sequence_number;
        if (seq < expected_next_seq_) {
            ++stats_.replay_rejections;
            return LinkVerdict::kRejectedReplay;
        }

        if (seq > expected_next_seq_) {
            ++stats_.sequence_gaps;
            stats_.frames_missing += seq - expected_next_seq_;
        }

        expected_next_seq_ = seq + 1U;
        ++stats_.packets_accepted;
        return LinkVerdict::kAccepted;
    }

    [[nodiscard]] const Stats& stats() const noexcept { return stats_; }

private:
    Stats stats_{};
    std::uint32_t expected_next_seq_{0};
};

}  // namespace cyber_bci
