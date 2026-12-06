#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <memory>
#include <numeric>
#include <optional>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "cyber_bci/config.hpp"
#include "cyber_bci/fault_injector.hpp"
#include "cyber_bci/link_monitor.hpp"
#include "cyber_bci/neural_simulator.hpp"
#include "cyber_bci/packet_encoder.hpp"
#include "cyber_bci/pipeline.hpp"

namespace {

using Clock = std::chrono::steady_clock;
using cyber_bci::ImplantConfig;

constexpr std::string_view kJsonSchema = "cyber-bci.telemetry.v1";
constexpr double kMaxDurationSec = 3600.0;  // uint32 microsecond timestamps wrap at ~71 min

struct RunOptions {
    double duration_sec{1.0};
    bool inject_faults{false};
    std::uint32_t fault_seed{1337};
};

struct ElectrodeFaultRecord {
    std::size_t channel{0};
    cyber_bci::ElectrodeFault fault{cyber_bci::ElectrodeFault::kNone};
};

/// Everything one simulation run measured. Filled by run_simulation(), then
/// printed either as human-readable text or as JSON for host tooling.
struct RunReport {
    std::string label;
    std::size_t num_channels{0};
    std::size_t frames{0};
    double simulated_sec{0.0};

    // On-chip firmware
    std::size_t ram_bytes{0};
    std::size_t packet_bytes{0};

    // Real-time budget
    double latency_mean_us{0.0};
    double latency_p99_us{0.0};
    double latency_max_us{0.0};
    double realtime_headroom_x{0.0};
    std::size_t deadline_misses{0};

    // Bandwidth
    double raw_bps{0.0};
    double telemetry_bps{0.0};
    double compression_x{0.0};
    double ble_utilization_pct{0.0};

    // Host receiver view of the link
    cyber_bci::LinkMonitor::Stats link{};

    // Spikes
    std::uint64_t spikes_detected_on_chip{0};
    std::uint64_t spikes_decoded{0};

    // Per-channel diagnostics (host view, from accepted frames + noise readout)
    std::vector<float> noise_rms_uv;
    std::vector<double> spike_rate_hz;
    std::vector<std::uint32_t> saturated_bins;

    // Simulation-only ground truth (a real host would not have this)
    std::uint64_t spikes_ground_truth{0};
    bool faults_enabled{false};
    std::uint32_t fault_seed{0};
    std::vector<ElectrodeFaultRecord> electrode_faults;
    std::vector<std::uint32_t> corrupted_frames;
    std::vector<std::uint32_t> dropped_frames;
    std::vector<std::uint32_t> replay_after_frames;

    std::vector<std::string> raster_rows;
};

template <std::size_t NumChannels>
RunReport run_simulation(std::string_view label, const RunOptions& opts, bool want_raster) {
    using Pipeline = cyber_bci::NeuralPipeline<NumChannels>;
    using Simulator = cyber_bci::NeuralSignalSimulator<NumChannels>;
    using FaultInjector = cyber_bci::ElectrodeFaultInjector<NumChannels>;

    RunReport report;
    report.label = std::string(label);
    report.num_channels = NumChannels;
    report.ram_bytes = sizeof(Pipeline);
    report.packet_bytes = Pipeline::kPacketSizeBytes;
    report.faults_enabled = opts.inject_faults;
    report.fault_seed = opts.fault_seed;

    const std::size_t total_frames = std::max<std::size_t>(
        1, static_cast<std::size_t>((opts.duration_sec * 1000.0) /
                                    static_cast<double>(ImplantConfig::kFrameDurationMs)));
    report.frames = total_frames;

    auto pipeline = std::make_unique<Pipeline>();
    auto simulator = std::make_unique<Simulator>();
    auto electrode_faults = std::make_unique<FaultInjector>(opts.fault_seed + 1U);
    cyber_bci::LinkFaultInjector link_faults(opts.fault_seed + 2U);
    cyber_bci::LinkMonitor monitor;

    if (opts.inject_faults) {
        electrode_faults->assign_demo_faults(opts.fault_seed);
        for (std::size_t ch = 0; ch < NumChannels; ++ch) {
            const auto fault = electrode_faults->fault(ch);
            if (fault != cyber_bci::ElectrodeFault::kNone) {
                report.electrode_faults.push_back({ch, fault});
            }
        }
    }

    // Pre-allocate one 20 ms frame of synthetic inputs outside the timed hot loop
    // so latency reflects pure DSP + detection + bit-packing firmware compute.
    std::vector<std::array<float, NumChannels>> frame_samples(ImplantConfig::kSamplesPerFrame);
    std::array<std::uint8_t, Pipeline::kPacketSizeBytes> packet_buf{};
    std::array<std::uint8_t, Pipeline::kPacketSizeBytes> tx_buf{};        // in-flight copy
    std::array<std::uint8_t, Pipeline::kPacketSizeBytes> captured_buf{};  // attacker's capture
    bool have_capture = false;
    std::array<std::uint8_t, NumChannels> decoded_counts{};

    std::vector<double> frame_latencies_us;
    frame_latencies_us.reserve(total_frames);

    std::vector<std::uint64_t> channel_spike_totals(NumChannels, 0);
    report.saturated_bins.assign(NumChannels, 0);

    constexpr std::size_t kRasterChannels = (NumChannels < 16) ? NumChannels : 16;
    const std::size_t raster_frames = std::min<std::size_t>(total_frames, 50);  // 1.0 s preview
    if (want_raster) {
        // Blank = frame never accepted by the host (lost or rejected on the link).
        report.raster_rows.assign(kRasterChannels, std::string(raster_frames, ' '));
    }

    std::uint64_t total_packet_bytes = 0;
    std::uint64_t sample_counter = 0;

    // Host receive path: validate, then fold accepted frames into diagnostics.
    auto deliver = [&](std::span<const std::uint8_t> packet) {
        cyber_bci::TelemetryHeader hdr{};
        if (monitor.on_packet(packet, hdr, decoded_counts) != cyber_bci::LinkVerdict::kAccepted) {
            return;
        }
        for (std::size_t ch = 0; ch < NumChannels; ++ch) {
            const std::uint8_t c = decoded_counts[ch];
            channel_spike_totals[ch] += c;
            report.spikes_decoded += c;
            if (c >= 15U) {
                ++report.saturated_bins[ch];
            }
        }
        if (want_raster && hdr.sequence_number < raster_frames) {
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
                report.raster_rows[ch][hdr.sequence_number] = sym;
            }
        }
    };

    for (std::size_t frame = 0; frame < total_frames; ++frame) {
        // 1) Synthesize raw neural ADC samples for this 20 ms window (not timed).
        //    Electrode faults corrupt the signal here, before the firmware sees it.
        for (std::size_t s = 0; s < ImplantConfig::kSamplesPerFrame; ++s) {
            const std::size_t injected = simulator->next_sample(frame_samples[s]);
            if (sample_counter + s >= ImplantConfig::kWarmupSamples) {
                report.spikes_ground_truth += injected;
            }
            if (opts.inject_faults) {
                electrode_faults->apply(frame_samples[s], sample_counter + s);
            }
        }

        // 2) Run real-time on-chip firmware hot loop (strictly zero heap allocations)
        std::optional<std::size_t> emitted_size;
        const auto t0 = Clock::now();
        for (std::size_t s = 0; s < ImplantConfig::kSamplesPerFrame; ++s) {
            const std::uint32_t ts_us = static_cast<std::uint32_t>(
                ((sample_counter + s) * 1'000'000ULL) /
                static_cast<std::uint64_t>(ImplantConfig::kSampleRateHz));
            auto res = pipeline->process_sample(frame_samples[s], ts_us, packet_buf);
            if (res.has_value()) {
                emitted_size = res;
            }
        }
        const auto t1 = Clock::now();

        frame_latencies_us.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
        sample_counter += ImplantConfig::kSamplesPerFrame;

        if (!emitted_size.has_value()) {
            continue;
        }

        // 3) Wireless link (optionally faulty), then host-side validation.
        total_packet_bytes += *emitted_size;
        const std::span<const std::uint8_t> packet(packet_buf.data(), *emitted_size);
        const auto frame_id = static_cast<std::uint32_t>(frame);
        const cyber_bci::LinkFault fate =
            opts.inject_faults ? link_faults.next() : cyber_bci::LinkFault::kNone;

        switch (fate) {
            case cyber_bci::LinkFault::kDrop:
                report.dropped_frames.push_back(frame_id);
                break;
            case cyber_bci::LinkFault::kCorrupt:
                std::copy(packet.begin(), packet.end(), tx_buf.begin());
                link_faults.corrupt(std::span<std::uint8_t>(tx_buf.data(), packet.size()));
                deliver(std::span<const std::uint8_t>(tx_buf.data(), packet.size()));
                report.corrupted_frames.push_back(frame_id);
                break;
            case cyber_bci::LinkFault::kReplay:
                deliver(packet);
                if (have_capture) {
                    deliver(std::span<const std::uint8_t>(captured_buf.data(), packet.size()));
                    report.replay_after_frames.push_back(frame_id);
                }
                break;
            case cyber_bci::LinkFault::kNone:
                deliver(packet);
                break;
        }

        // An eavesdropper records every clean packet it hears for later replay.
        if (fate == cyber_bci::LinkFault::kNone || fate == cyber_bci::LinkFault::kReplay) {
            std::copy(packet.begin(), packet.end(), captured_buf.begin());
            have_capture = true;
        }
    }

    // Latency statistics
    std::sort(frame_latencies_us.begin(), frame_latencies_us.end());
    report.latency_mean_us =
        std::accumulate(frame_latencies_us.begin(), frame_latencies_us.end(), 0.0) /
        static_cast<double>(frame_latencies_us.size());
    report.latency_p99_us = frame_latencies_us[std::min<std::size_t>(
        frame_latencies_us.size() - 1, (frame_latencies_us.size() * 99) / 100)];
    report.latency_max_us = frame_latencies_us.back();
    report.realtime_headroom_x =
        static_cast<double>(ImplantConfig::kFrameDeadlineUs) / report.latency_mean_us;
    report.deadline_misses = static_cast<std::size_t>(std::count_if(
        frame_latencies_us.begin(), frame_latencies_us.end(), [](double us) {
            return us > static_cast<double>(ImplantConfig::kFrameDeadlineUs);
        }));

    // Bandwidth & compression statistics (what the firmware put on the air)
    report.simulated_sec =
        static_cast<double>(total_frames * ImplantConfig::kFrameDurationMs) / 1000.0;
    report.raw_bps = cyber_bci::raw_bitrate_bps(NumChannels);
    report.telemetry_bps =
        (static_cast<double>(total_packet_bytes) * 8.0) / report.simulated_sec;
    report.compression_x = report.raw_bps / report.telemetry_bps;
    report.ble_utilization_pct =
        (report.telemetry_bps / ImplantConfig::kBlePracticalBudgetBps) * 100.0;

    report.link = monitor.stats();
    report.spikes_detected_on_chip = pipeline->total_spikes_detected();

    // Per-channel diagnostics. Firing rate uses only frames the host accepted.
    const double accepted_sec = static_cast<double>(report.link.packets_accepted) *
                                static_cast<double>(ImplantConfig::kFrameDurationMs) / 1000.0;
    report.noise_rms_uv.resize(NumChannels);
    report.spike_rate_hz.resize(NumChannels);
    for (std::size_t ch = 0; ch < NumChannels; ++ch) {
        report.noise_rms_uv[ch] = pipeline->channel_noise_rms_uv(ch);
        report.spike_rate_hz[ch] =
            (accepted_sec > 0.0) ? static_cast<double>(channel_spike_totals[ch]) / accepted_sec
                                 : 0.0;
    }

    return report;
}

// ---------------------------------------------------------------------------
// Human-readable output
// ---------------------------------------------------------------------------

std::string join_channels(const std::vector<ElectrodeFaultRecord>& faults,
                          cyber_bci::ElectrodeFault kind) {
    std::string out;
    for (const auto& f : faults) {
        if (f.fault == kind) {
            if (!out.empty()) {
                out += ",";
            }
            out += std::to_string(f.channel);
        }
    }
    return out.empty() ? "-" : out;
}

void print_text_report(const RunReport& r) {
    std::cout << "====================================================================\n";
    std::cout << " " << r.label << " (" << r.num_channels << " ch @ "
              << static_cast<int>(ImplantConfig::kSampleRateHz) << " Hz, " << std::fixed
              << std::setprecision(2) << r.simulated_sec << " s simulated)\n";
    std::cout << "====================================================================\n";
    std::cout << "  Firmware RAM footprint : " << std::setw(8) << r.ram_bytes << " bytes ("
              << std::setprecision(2) << (static_cast<double>(r.ram_bytes) / 1024.0)
              << " KB, zero heap allocs)\n";
    std::cout << "  Telemetry packet size  : " << std::setw(8) << r.packet_bytes
              << " bytes / 20 ms frame (50 Hz)\n";
    std::cout << "  Raw 10-bit ADC bitrate : " << std::setw(8) << std::setprecision(2)
              << (r.raw_bps / 1e6) << " Mbps\n";
    std::cout << "  Compressed telemetry   : " << std::setw(8) << std::setprecision(2)
              << (r.telemetry_bps / 1e3) << " kbps (" << std::setprecision(1) << r.compression_x
              << "x compression, " << std::setprecision(2) << r.ble_utilization_pct
              << "% of 1 Mbps BLE)\n";
    std::cout << "  Frame latency (mean)   : " << std::setw(8) << std::setprecision(1)
              << r.latency_mean_us << " us  (deadline: " << ImplantConfig::kFrameDeadlineUs
              << " us -> " << std::setprecision(1) << r.realtime_headroom_x << "x real-time)\n";
    std::cout << "  Frame latency (p99)    : " << std::setw(8) << std::setprecision(1)
              << r.latency_p99_us << " us\n";

    const double match_pct =
        (r.spikes_ground_truth > 0)
            ? 100.0 * static_cast<double>(r.spikes_detected_on_chip) /
                  static_cast<double>(r.spikes_ground_truth)
            : 0.0;
    std::cout << "  Spikes (det / truth)   : " << r.spikes_detected_on_chip << " / "
              << r.spikes_ground_truth << " (" << std::setprecision(1) << match_pct
              << "% match)\n";
    std::cout << "  Host link (accepted)   : " << r.link.packets_accepted << " / " << r.frames
              << " frames (CRC fail: " << r.link.crc_failures
              << ", other decode: " << r.link.other_decode_errors
              << ", replays rejected: " << r.link.replay_rejections
              << ", missing: " << r.link.frames_missing << ")\n";

    if (r.faults_enabled) {
        using cyber_bci::ElectrodeFault;
        std::cout << "\n  Injected faults (ground truth, seed " << r.fault_seed << "):\n";
        std::cout << "    open_circuit ch : " << join_channels(r.electrode_faults, ElectrodeFault::kOpenCircuit) << "\n";
        std::cout << "    high_noise ch   : " << join_channels(r.electrode_faults, ElectrodeFault::kHighNoise) << "\n";
        std::cout << "    artifact ch     : " << join_channels(r.electrode_faults, ElectrodeFault::kArtifact) << "\n";
        std::cout << "    link events     : " << r.corrupted_frames.size() << " corrupted, "
                  << r.dropped_frames.size() << " dropped, " << r.replay_after_frames.size()
                  << " replayed\n";
    }

    if (!r.raster_rows.empty()) {
        std::cout << "\n  Spike Raster Preview (first " << r.raster_rows.size() << " channels, "
                  << r.raster_rows.front().size()
                  << " x 20 ms bins; .=0 |=1 #=2 @=3+, blank=frame lost):\n";
        for (std::size_t ch = 0; ch < r.raster_rows.size(); ++ch) {
            std::cout << "    ch" << std::setw(2) << std::setfill('0') << ch << std::setfill(' ')
                      << " [" << r.raster_rows[ch] << "]\n";
        }
    }
    std::cout << "\n";
}

// ---------------------------------------------------------------------------
// JSON output (dependency-free writer; pretty objects, inline number arrays)
// ---------------------------------------------------------------------------

class JsonWriter {
public:
    explicit JsonWriter(std::ostream& os) : os_(os) {}

    void begin_object() { open('{', false); }
    void end_object() { close('}'); }
    void begin_array(bool inline_items) { open('[', inline_items); }
    void end_array() { close(']'); }

    void key(std::string_view k) {
        item_prefix();
        write_string(k);
        os_ << ": ";
        after_key_ = true;
    }

    void value(std::string_view v) {
        value_prefix();
        write_string(v);
    }
    void value(const char* v) { value(std::string_view(v)); }
    void value(bool v) {
        value_prefix();
        os_ << (v ? "true" : "false");
    }
    void value(std::uint64_t v) {
        value_prefix();
        os_ << v;
    }
    void value(std::uint32_t v) { value(static_cast<std::uint64_t>(v)); }
    void value(double v, int precision) {
        value_prefix();
        if (!std::isfinite(v)) {
            os_ << "null";
            return;
        }
        std::ostringstream tmp;
        tmp << std::fixed << std::setprecision(precision) << v;
        os_ << tmp.str();
    }

    template <typename T>
    void field(std::string_view k, const T& v) {
        key(k);
        value(v);
    }
    void field(std::string_view k, double v, int precision) {
        key(k);
        value(v, precision);
    }

    void finish() { os_ << "\n"; }

private:
    struct Level {
        bool first{true};
        bool inline_items{false};
    };

    void open(char bracket, bool inline_items) {
        value_prefix();
        os_ << bracket;
        stack_.push_back(Level{true, inline_items});
    }

    void close(char bracket) {
        const Level level = stack_.back();
        stack_.pop_back();
        if (!level.first && !level.inline_items) {
            newline_indent();
        }
        os_ << bracket;
    }

    void value_prefix() {
        if (after_key_) {
            after_key_ = false;
            return;
        }
        item_prefix();
    }

    void item_prefix() {
        if (stack_.empty()) {
            return;
        }
        Level& level = stack_.back();
        if (!level.first) {
            os_ << ',';
            if (level.inline_items) {
                os_ << ' ';
            }
        }
        if (!level.inline_items) {
            newline_indent();
        }
        level.first = false;
    }

    void newline_indent() {
        os_ << '\n' << std::string(stack_.size() * 2, ' ');
    }

    void write_string(std::string_view s) {
        os_ << '"';
        for (const char c : s) {
            switch (c) {
                case '"':
                    os_ << "\\\"";
                    break;
                case '\\':
                    os_ << "\\\\";
                    break;
                case '\n':
                    os_ << "\\n";
                    break;
                case '\t':
                    os_ << "\\t";
                    break;
                default:
                    if (static_cast<unsigned char>(c) < 0x20) {
                        std::ostringstream hex;
                        hex << "\\u" << std::hex << std::setw(4) << std::setfill('0')
                            << static_cast<int>(c);
                        os_ << hex.str();
                    } else {
                        os_ << c;
                    }
            }
        }
        os_ << '"';
    }

    std::ostream& os_;
    std::vector<Level> stack_;
    bool after_key_{false};
};

void write_frame_list(JsonWriter& w, std::string_view k, const std::vector<std::uint32_t>& frames) {
    w.key(k);
    w.begin_array(true);
    for (const std::uint32_t f : frames) {
        w.value(f);
    }
    w.end_array();
}

void write_run_json(JsonWriter& w, const RunReport& r) {
    w.begin_object();
    w.field("label", std::string_view(r.label));
    w.field("num_channels", static_cast<std::uint64_t>(r.num_channels));
    w.field("frames", static_cast<std::uint64_t>(r.frames));
    w.field("simulated_sec", r.simulated_sec, 3);

    w.key("firmware");
    w.begin_object();
    w.field("ram_bytes", static_cast<std::uint64_t>(r.ram_bytes));
    w.field("packet_bytes", static_cast<std::uint64_t>(r.packet_bytes));
    w.field("heap_allocs_in_hot_loop", std::uint64_t{0});
    w.end_object();

    w.key("realtime");
    w.begin_object();
    w.field("deadline_us", static_cast<std::uint64_t>(ImplantConfig::kFrameDeadlineUs));
    w.field("latency_mean_us", r.latency_mean_us, 1);
    w.field("latency_p99_us", r.latency_p99_us, 1);
    w.field("latency_max_us", r.latency_max_us, 1);
    w.field("headroom_x", r.realtime_headroom_x, 1);
    w.field("deadline_misses", static_cast<std::uint64_t>(r.deadline_misses));
    w.end_object();

    w.key("bandwidth");
    w.begin_object();
    w.field("raw_bps", r.raw_bps, 0);
    w.field("telemetry_bps", r.telemetry_bps, 0);
    w.field("compression_x", r.compression_x, 1);
    w.field("ble_utilization_pct", r.ble_utilization_pct, 2);
    w.end_object();

    w.key("link");
    w.begin_object();
    w.field("frames_expected", static_cast<std::uint64_t>(r.frames));
    w.field("packets_received", r.link.packets_received);
    w.field("packets_accepted", r.link.packets_accepted);
    w.field("crc_failures", r.link.crc_failures);
    w.field("other_decode_errors", r.link.other_decode_errors);
    w.field("replay_rejections", r.link.replay_rejections);
    w.field("sequence_gaps", r.link.sequence_gaps);
    w.field("frames_missing", r.link.frames_missing);
    w.end_object();

    w.key("spikes");
    w.begin_object();
    w.field("detected_on_chip", r.spikes_detected_on_chip);
    w.field("decoded_from_accepted_frames", r.spikes_decoded);
    w.end_object();

    w.key("channels");
    w.begin_object();
    w.key("noise_rms_uv");
    w.begin_array(true);
    for (const float v : r.noise_rms_uv) {
        w.value(static_cast<double>(v), 2);
    }
    w.end_array();
    w.key("spike_rate_hz");
    w.begin_array(true);
    for (const double v : r.spike_rate_hz) {
        w.value(v, 1);
    }
    w.end_array();
    w.key("saturated_bins");
    w.begin_array(true);
    for (const std::uint32_t v : r.saturated_bins) {
        w.value(v);
    }
    w.end_array();
    w.end_object();

    w.key("ground_truth");
    w.begin_object();
    w.field("note",
            "Simulation-only data a real host would not have. tools/grok_triage.py strips this "
            "object before anything is sent to the API and uses it only to score the result.");
    w.field("spikes_injected", r.spikes_ground_truth);
    w.key("fault_injection");
    w.begin_object();
    w.field("enabled", r.faults_enabled);
    w.field("seed", r.fault_seed);
    w.key("electrode_faults");
    w.begin_array(false);
    for (const auto& f : r.electrode_faults) {
        w.begin_object();
        w.field("channel", static_cast<std::uint64_t>(f.channel));
        w.field("type", cyber_bci::to_string(f.fault));
        w.end_object();
    }
    w.end_array();
    w.key("link_events");
    w.begin_object();
    write_frame_list(w, "corrupted_frames", r.corrupted_frames);
    write_frame_list(w, "dropped_frames", r.dropped_frames);
    write_frame_list(w, "replay_after_frames", r.replay_after_frames);
    w.end_object();
    w.end_object();
    w.end_object();

    w.end_object();
}

void print_json_report(const std::vector<RunReport>& runs) {
    JsonWriter w(std::cout);
    w.begin_object();
    w.field("schema", kJsonSchema);
    w.field("generator", "cyber_bci_sim");

    w.key("implant_config");
    w.begin_object();
    w.field("sample_rate_hz", static_cast<double>(ImplantConfig::kSampleRateHz), 0);
    w.field("adc_bits", static_cast<std::uint64_t>(ImplantConfig::kAdcBits));
    w.field("frame_ms", static_cast<std::uint64_t>(ImplantConfig::kFrameDurationMs));
    w.key("bandpass_hz");
    w.begin_array(true);
    w.value(static_cast<double>(ImplantConfig::kBandpassLowHz), 0);
    w.value(static_cast<double>(ImplantConfig::kBandpassHighHz), 0);
    w.end_array();
    w.field("threshold_sigma", static_cast<double>(ImplantConfig::kDefaultThresholdSigma), 1);
    w.field("refractory_ms",
            static_cast<double>(ImplantConfig::kRefractorySamples) * 1000.0 /
                static_cast<double>(ImplantConfig::kSampleRateHz),
            2);
    w.field("noise_floor_clamp_uv",
            static_cast<double>(cyber_bci::SpikeDetectorConfig{}.min_noise_rms_uv), 1);
    w.field("max_spike_count_per_frame", std::uint64_t{15});
    w.field("ble_budget_bps", ImplantConfig::kBlePracticalBudgetBps, 0);
    w.field("link_protection", "CRC-16/CCITT-FALSE only (no encryption or authentication yet)");
    w.end_object();

    w.key("runs");
    w.begin_array(false);
    for (const auto& r : runs) {
        write_run_json(w, r);
    }
    w.end_array();
    w.end_object();
    w.finish();
}

// ---------------------------------------------------------------------------
// CLI
// ---------------------------------------------------------------------------

void print_usage(const char* prog) {
    std::cout << "Usage: " << prog << " [options]\n"
              << "  --duration <sec>     Simulated recording length (default: 1.0, max: 3600)\n"
              << "  --ch64-only          Run only the 64-channel simulation\n"
              << "  --n1-only            Run only the 1024-channel N1-scale benchmark\n"
              << "  --inject-faults      Simulate dead, noisy, and artifact electrodes plus\n"
              << "                       corrupted, dropped, and replayed link packets\n"
              << "  --fault-seed <n>     Seed for the fault scenario (default: 1337)\n"
              << "  --json               Print machine-readable JSON to stdout (for tools/)\n"
              << "  --help               Show this help message\n";
}

bool parse_double(const char* text, double& out) {
    try {
        std::size_t used = 0;
        out = std::stod(text, &used);
        return used == std::string_view(text).size();
    } catch (const std::exception&) {
        return false;
    }
}

bool parse_u32(const char* text, std::uint32_t& out) {
    try {
        std::size_t used = 0;
        const unsigned long v = std::stoul(text, &used);
        if (used != std::string_view(text).size() || v > 0xFFFFFFFFUL || text[0] == '-') {
            return false;
        }
        out = static_cast<std::uint32_t>(v);
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

}  // namespace

int main(int argc, char** argv) {
    RunOptions opts;
    bool run_ch64 = true;
    bool run_n1 = true;
    bool json = false;

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--duration" && i + 1 < argc) {
            if (!parse_double(argv[++i], opts.duration_sec) || !(opts.duration_sec > 0.0) ||
                opts.duration_sec > kMaxDurationSec) {
                std::cerr << "Invalid --duration (expected seconds in (0, 3600]): " << argv[i]
                          << "\n";
                return 1;
            }
        } else if (arg == "--fault-seed" && i + 1 < argc) {
            if (!parse_u32(argv[++i], opts.fault_seed)) {
                std::cerr << "Invalid --fault-seed (expected unsigned 32-bit integer): "
                          << argv[i] << "\n";
                return 1;
            }
        } else if (arg == "--ch64-only") {
            run_ch64 = true;
            run_n1 = false;
        } else if (arg == "--n1-only") {
            run_ch64 = false;
            run_n1 = true;
        } else if (arg == "--inject-faults") {
            opts.inject_faults = true;
        } else if (arg == "--json") {
            json = true;
        } else if (arg == "--help" || arg == "-h") {
            print_usage(argv[0]);
            return 0;
        } else {
            std::cerr << "Unknown argument: " << arg << "\n";
            print_usage(argv[0]);
            return 1;
        }
    }

    std::vector<RunReport> runs;
    if (run_ch64) {
        runs.push_back(run_simulation<64>("Standard Implant Prototype", opts, !json));
    }
    if (run_n1) {
        runs.push_back(run_simulation<1024>("Neuralink N1-Scale Benchmark", opts, false));
    }

    if (json) {
        print_json_report(runs);
        return 0;
    }

    std::cout << "\nCyber-BCI Phase 1: Real-Time On-Chip Spike Detector & Telemetry Compressor\n\n";
    for (const auto& r : runs) {
        print_text_report(r);
    }
    return 0;
}
