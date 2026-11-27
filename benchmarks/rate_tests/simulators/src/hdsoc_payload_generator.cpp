#include "hdsoc_payload_generator.h"
#include "synthetic_signal.h"
#include "simulator_bank_format.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <endian.h>
#include <limits>
#include <stdexcept>

namespace zmq_publisher::benchmarks {
namespace {

#pragma pack(push, 1)
struct EventHeader {
    std::uint16_t event_header;
    std::uint8_t event_info;
    std::uint32_t event_index;
    std::uint32_t event_reference_time;
    std::uint32_t time_threshold;
    std::uint32_t event_completion_time_us;
    std::uint32_t clock_frequency;
    std::uint16_t packet_size;
    std::uint64_t channel_mask;
    std::uint8_t num_windows;
    std::uint16_t num_packets;
};

struct Packet {
    std::uint16_t packet_header;
    std::uint8_t packet_info;
    std::uint8_t channel;
    std::uint32_t trigger_time;
    std::uint16_t logical_position;
    std::uint16_t window_position;
    std::array<std::uint16_t, 32> trace;
    std::uint16_t parser_index;
    std::uint16_t packet_footer;
};

struct EventFooter {
    std::uint16_t event_footer;
};

struct TimeData {
    std::uint64_t collection_cycle_index;
    std::uint64_t collection_cycle_timestamp_ns;
    double udp_time;
    double parse_time;
    double event_time;
    double total_time;
    std::uint64_t data_processed;
    double data_rate;
};
#pragma pack(pop)

template <typename Value> void append(std::vector<std::byte>& output, const Value& value) {
    const auto old_size = output.size();
    output.resize(old_size + sizeof(Value));
    std::memcpy(output.data() + old_size, &value, sizeof(Value));
}

} // namespace

HdsocPayloadGenerator::HdsocPayloadGenerator()
    : HdsocPayloadGenerator(wire::builder_mode(),
                            wire::number("ZMQ_RATE_TEST_HDSOC_WINDOWS", 8, 61),
                            wire::number("ZMQ_RATE_TEST_DUMMY_CUT_EVERY", 0, 1000000)) {}
HdsocPayloadGenerator::HdsocPayloadGenerator(bool builder_mode, unsigned windows,
                                             unsigned dummy_every)
    : builder_mode_(builder_mode), windows_(windows), dummy_every_(dummy_every) {
    if (!windows || windows > 61)
        throw std::invalid_argument("HDSoC windows must be 1..61");
    if (!builder_mode && dummy_every)
        throw std::invalid_argument("Dummy selection requires builder mode");
}
std::string_view HdsocPayloadGenerator::detector_name() const noexcept { return "hdsoc"; }
std::vector<DetectorBank> HdsocPayloadGenerator::generate(std::size_t requested_payload_bytes,
                                                          uint64_t sequence) const {
    const uint64_t start = sequence * 1000000, end = start + 1000000;
    // Different source-event multiplicity each cycle, but one timing measurement per board/cycle.
    const unsigned source_count = builder_mode_ ? 3 : 1;
    const auto per_source = requested_payload_bytes / source_count;
    const unsigned channels = std::clamp<std::size_t>(per_source / (80 * windows_), 1, 32);
    const unsigned packets = channels * windows_;
    wire::HBuilder header;
    header.start = start;
    header.end = end;
    wire::HCollector collector;
    collector.cycle = sequence;
    collector.start = start;
    collector.end = end;
    wire::HSelection selection;
    selection.cycle = sequence;
    std::strcpy(selection.cut.id, "dummy");
    selection.cut.enabled = dummy_every_ != 0;
    selection.cut.priority = 200;
    std::vector<std::byte> sources;
    std::vector<DetectorBank> standalone;
    for (unsigned board = 0; board < (builder_mode_ ? 2u : 1u); ++board) {
        const unsigned events = builder_mode_ ? 1 + ((sequence + board) % 2) : 1;
        const TimeData timing{sequence, start, 0, 0, 0, 0, uint64_t(events) * (38 + packets * 80),
                              0};
        for (unsigned event = 0; event < events; ++event) {
            const bool rejected =
                dummy_every_ && (sequence * 4 + board * 2 + event + 1) % dummy_every_ == 0;
            ++collector.input_events;
            collector.input_packets += packets;
            if (selection.cut.enabled) {
                ++selection.cut.evaluated;
                selection.cut.input += packets;
            }
            if (rejected) {
                ++selection.cut.modified;
                selection.cut.removed += packets;
                continue;
            }
            ++header.sources;
            header.packets += packets;
            ++collector.output_events;
            collector.output_packets += packets;
            EventHeader h{0xbbbb,
                          0,
                          uint32_t(sequence * 4 + board * 2 + event),
                          uint32_t(sequence),
                          0,
                          0,
                          250000000,
                          sizeof(Packet),
                          (uint64_t(1) << channels) - 1,
                          uint8_t(windows_),
                          uint16_t(packets)};
            DetectorBank data{{'H', 'D', '0', '0', '\0'}, {}};
            append(data.bytes, h);
            for (unsigned channel = 0; channel < channels; ++channel)
                for (unsigned window = 0; window < windows_; ++window) {
                    Packet packet{};
                    packet.packet_header = 0xaaaa;
                    packet.channel = channel;
                    packet.trigger_time = uint32_t(sequence * 10000 + event * 100);
                    packet.logical_position = 0; // Firmware 957.
                    packet.window_position = window;
                    packet.parser_index = channel * windows_ + window;
                    packet.packet_footer = 0xffff;
                    const auto seed = SyntheticSignal::seed(0x4844534f43ULL + board,
                                                            sequence * 2 + event, channel);
                    const auto rise = std::min(6.0, double(windows_)), fall = rise * 6;
                    const auto onset = windows_ * 16 - std::min(24u, windows_ * 4) +
                                       SyntheticSignal::trigger_jitter(seed, 2);
                    for (unsigned sample = 0; sample < 32; ++sample) {
                        const auto index = window * 32 + sample;
                        const auto value =
                            1800 + channel + SyntheticSignal::noise(seed + index, 3) +
                            SyntheticSignal::double_exponential_pulse(index, onset, rise, fall,
                                                                      480);
                        packet.trace[sample] =
                            htobe16(uint16_t(std::clamp(std::lround(value), 0l, 4095l)));
                    }
                    append(data.bytes, packet);
                }
            append(data.bytes, EventFooter{0xeeee});
            DetectorBank ht{{'H', 'T', '0', '0', '\0'}, {}};
            append(ht.bytes, timing);
            if (builder_mode_) {
                wire::append(sources,
                             wire::HSource{uint16_t(board), 0, uint32_t(data.bytes.size()), 64});
                wire::append_bytes(sources, data.bytes);
                wire::append_bytes(sources, ht.bytes);
            } else {
                standalone.push_back(std::move(data));
                standalone.push_back(std::move(ht));
            }
        }
    }
    if (!builder_mode_)
        return standalone;
    DetectorBank hb{{'H', 'B', '0', '0', '\0'}, {}}, hc{{'H', 'C', '0', '0', '\0'}, {}},
        hs{{'H', 'S', '0', '0', '\0'}, {}};
    wire::append(hb.bytes, header);
    wire::append_bytes(hb.bytes, sources);
    wire::append(hc.bytes, collector);
    wire::append(hs.bytes, selection);
    return {std::move(hb), std::move(hc), std::move(hs)};
}
} // namespace zmq_publisher::benchmarks
