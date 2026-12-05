#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <memory>
#include <numeric>
#include <string>
#include <string_view>
#include <vector>

#include "cyber_bci/config.hpp"
#include "cyber_bci/neural_simulator.hpp"
#include "cyber_bci/packet_encoder.hpp"
#include "cyber_bci/pipeline.hpp"

namespace {

using Clock = std::chrono::steady_clock;

template <std::size_t NumChannels>
void run_benchmark(std::string_view label, double duration_sec, bool show_raster) {
    using Pipeline = cyber_bci::NeuralPipeline<NumChannels>;
    using Simulator = cyber_bci::NeuralSignalSimulator<NumChannels>;

    const std::size_t total_frames =
        std::max<std::size_t>(1, static_cast<std::size_t>(
                                     (duration_sec * 1000.0) /
                                     static_cast<double>(cyber_bci::ImplantConfig::kFrameDurationMs)));

    auto pipeline = std::make_unique<Pipeline>();
    auto simulator = std::make_unique<Simulator>();

    // Pre-allocate one 20 ms frame of synthetic inputs outside the timed hot loop
    // so latency reflects pure DSP + detection + bit-packing firmware compute.
    std::vector<std::array<float, NumChannels>> frame_samples(
        cyber_bci::ImplantConfig::kSamplesPerFrame);
    std::array<std::uint8_t, Pipeline::kPacketSizeBytes> packet_buf{};
    std::array<std::uint8_t, NumChannels> decoded_counts{};

    std::vector<double> frame_latencies_us;
    frame_latencies_us.reserve(total_frames);

    constexpr std::size_t kRasterChannels = (NumChannels < 16) ? NumChannels : 16;
    constexpr std::size_t kRasterFrames = 50;  // 1.0 s preview
    std::array<std::string, kRasterChannels> raster_rows;

    std::uint64_t gt_spikes_post_warmup = 0;
    std::uint64_t decoded_packets = 0;
    std::uint64_t decode_failures = 0;
    std::uint64_t total_packet_bytes = 0;
    std::uint64_t sample_counter = 0;

    for (std::size_t frame = 0; frame < total_frames; ++frame) {
        // 1) Synthesize raw neural ADC samples for this 20 ms window (not timed)
        for (std::size_t s = 0; s < cyber_bci::ImplantConfig::kSamplesPerFrame; ++s) {
            const std::size_t injected = simulator->next_sample(frame_samples[s]);
            if (sample_counter + s >= cyber_bci::ImplantConfig::kWarmupSamples) {
                gt_spikes_post_warmup += injected;
            }
        }

        // 2) Run real-time on-chip firmware hot loop (strictly zero heap allocations)
        std::optional<std::size_t> emitted_size;
        const auto t0 = Clock::now();
        for (std::size_t s = 0; s < cyber_bci::ImplantConfig::kSamplesPerFrame; ++s) {
            const std::uint32_t ts_us = static_cast<std::uint32_t>(
                ((sample_counter + s) * 1'000'000ULL) /
                static_cast<std::uint64_t>(cyber_bci::ImplantConfig::kSampleRateHz));
            auto res = pipeline->process_sample(frame_samples[s], ts_us, packet_buf);
            if (res.has_value()) {
                emitted_size = res;
            }
        }
        const auto t1 = Clock::now();

        const double elapsed_us =
            std::chrono::duration<double, std::micro>(t1 - t0).count();
        frame_latencies_us.push_back(elapsed_us);
        sample_counter += cyber_bci::ImplantConfig::kSamplesPerFrame;

        // 3) Host-side packet decode + CRC integrity verification
        if (emitted_size.has_value()) {
            total_packet_bytes += *emitted_size;
            cyber_bci::TelemetryHeader hdr{};
            const auto err = cyber_bci::decode_telemetry_packet(
                std::span<const std::uint8_t>(packet_buf.data(), *emitted_size), hdr,
                decoded_counts);
            if (err == cyber_bci::DecodeError::kOk && hdr.sequence_number == frame) {
                ++decoded_packets;
                if (show_raster && frame < kRasterFrames) {
                    for (std::size_t ch = 0; ch < kRasterChannels; ++ch) {
                        const std::uint8_t c = decoded_counts[ch];
                        char sym = '.';
                        if (c == 1) {
                            sym = '|';
                        } else if (c == 2) {
                            sym = '#';
                        } else if (c >= 3) {
                            sym = '@';
                        }
                        raster_rows[ch].push_back(sym);
                    }
                }
            } else {
                ++decode_failures;
            }
        }
    }

    // Latency statistics
    std::sort(frame_latencies_us.begin(), frame_latencies_us.end());
    const double mean_us =
        std::accumulate(frame_latencies_us.begin(), frame_latencies_us.end(), 0.0) /
        static_cast<double>(frame_latencies_us.size());
    const double p99_us =
        frame_latencies_us[static_cast<std::size_t>(
            std::min<std::size_t>(frame_latencies_us.size() - 1,
                                  (frame_latencies_us.size() * 99) / 100))];
    const double realtime_headroom =
        static_cast<double>(cyber_bci::ImplantConfig::kFrameDeadlineUs) / mean_us;

    // Bandwidth & compression statistics
    const double simulated_sec =
        static_cast<double>(total_frames * cyber_bci::ImplantConfig::kFrameDurationMs) / 1000.0;
    const double raw_bps = cyber_bci::raw_bitrate_bps(NumChannels);
    const double compressed_bps =
        (static_cast<double>(total_packet_bytes) * 8.0) / simulated_sec;
    const double compression_ratio = raw_bps / compressed_bps;
    const double ble_utilization_pct =
        (compressed_bps / cyber_bci::ImplantConfig::kBlePracticalBudgetBps) * 100.0;

    const double detected_ratio_pct =
        (gt_spikes_post_warmup > 0)
            ? (100.0 * static_cast<double>(pipeline->total_spikes_detected()) /
               static_cast<double>(gt_spikes_post_warmup))
            : 0.0;

    std::cout << "====================================================================\n";
    std::cout << " " << label << " (" << NumChannels << " ch @ "
              << static_cast<int>(cyber_bci::ImplantConfig::kSampleRateHz) << " Hz, "
              << std::fixed << std::setprecision(2) << simulated_sec << " s simulated)\n";
    std::cout << "====================================================================\n";
    std::cout << "  Firmware RAM footprint : " << std::setw(8) << sizeof(Pipeline)
              << " bytes (" << std::setprecision(2)
              << (static_cast<double>(sizeof(Pipeline)) / 1024.0) << " KB, zero heap allocs)\n";
    std::cout << "  Telemetry packet size  : " << std::setw(8) << Pipeline::kPacketSizeBytes
              << " bytes / 20 ms frame (50 Hz)\n";
    std::cout << "  Raw 10-bit ADC bitrate : " << std::setw(8) << std::setprecision(2)
              << (raw_bps / 1e6) << " Mbps\n";
    std::cout << "  Compressed telemetry   : " << std::setw(8) << std::setprecision(2)
              << (compressed_bps / 1e3) << " kbps (" << std::setprecision(1)
              << compression_ratio << "x compression, " << std::setprecision(2)
              << ble_utilization_pct << "% of 1 Mbps BLE)\n";
    std::cout << "  Frame latency (mean)   : " << std::setw(8) << std::setprecision(1) << mean_us
              << " us  (deadline: " << cyber_bci::ImplantConfig::kFrameDeadlineUs
              << " us -> " << std::setprecision(1) << realtime_headroom << "x real-time)\n";
    std::cout << "  Frame latency (p99)    : " << std::setw(8) << std::setprecision(1) << p99_us
              << " us\n";
    std::cout << "  Spikes (det / truth)   : " << pipeline->total_spikes_detected() << " / "
              << gt_spikes_post_warmup << " (" << std::setprecision(1) << detected_ratio_pct
              << "% match)\n";
    std::cout << "  Packets verified (CRC) : " << decoded_packets << " / " << total_frames
              << " (errors: " << decode_failures << ")\n";

    if (show_raster) {
        std::cout << "\n  Spike Raster Preview (first " << kRasterChannels << " channels, "
                  << std::min(total_frames, kRasterFrames)
                  << " x 20 ms bins; .=0 |=1 #=2 @=3+):\n";
        for (std::size_t ch = 0; ch < kRasterChannels; ++ch) {
            std::cout << "    ch" << std::setw(2) << std::setfill('0') << ch
                      << std::setfill(' ') << " [" << raster_rows[ch] << "]\n";
        }
    }
    std::cout << "\n";
}

void print_usage(const char* prog) {
    std::cout << "Usage: " << prog << " [options]\n"
              << "  --duration <sec>   Simulated recording length (default: 1.0)\n"
              << "  --ch64-only        Run only the 64-channel simulation\n"
              << "  --n1-only          Run only the 1024-channel N1-scale benchmark\n"
              << "  --help             Show this help message\n";
}

}  // namespace

int main(int argc, char** argv) {
    double duration_sec = 1.0;
    bool run_ch64 = true;
    bool run_n1 = true;

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--duration" && i + 1 < argc) {
            duration_sec = std::stod(argv[++i]);
        } else if (arg == "--ch64-only") {
            run_ch64 = true;
            run_n1 = false;
        } else if (arg == "--n1-only") {
            run_ch64 = false;
            run_n1 = true;
        } else if (arg == "--help" || arg == "-h") {
            print_usage(argv[0]);
            return 0;
        } else {
            std::cerr << "Unknown argument: " << arg << "\n";
            print_usage(argv[0]);
            return 1;
        }
    }

    std::cout << "\nCyber-BCI Phase 1: Real-Time On-Chip Spike Detector & Telemetry Compressor\n\n";

    if (run_ch64) {
        run_benchmark<64>("Standard Implant Prototype", duration_sec, true);
    }
    if (run_n1) {
        run_benchmark<1024>("Neuralink N1-Scale Benchmark", duration_sec, false);
    }

    return 0;
}
