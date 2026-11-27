#include "sampic_payload_generator.h"
#include "synthetic_signal.h"
#include "simulator_bank_format.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <string_view>

namespace zmq_publisher::benchmarks {
namespace {

SampicSimulationMode mode_from_environment() {
    const char* value = std::getenv("ZMQ_RATE_TEST_SAMPIC_MODE");
    if (value == nullptr || std::string_view(value) == "periodic_readout") {
        return SampicSimulationMode::periodic_readout;
    }
    if (std::string_view(value) == "time_grouping") {
        return SampicSimulationMode::time_grouping;
    }
    const std::string_view mode(value);
    if (mode == "default")
        return SampicSimulationMode::default_grouping;
    if (mode == "external_gated_trigger")
        return SampicSimulationMode::external_gated_trigger;
    if (mode == "vendor_passthrough")
        return SampicSimulationMode::vendor_passthrough;
    throw std::invalid_argument("ZMQ_RATE_TEST_SAMPIC_MODE must be default, time_grouping, "
                                "external_gated_trigger, or vendor_passthrough");
}

bool dqm_mode_from_environment() {
    const char* value = std::getenv("ZMQ_RATE_TEST_SAMPIC_DQM_MODE");
    return value != nullptr && std::string_view(value) != "0";
}

struct OnlineAtarHit {
    int layer;
    int strip;
    double time_nanoseconds;
    double charge_fraction;
};

std::vector<OnlineAtarHit> generate_online_atar_time_group(std::uint64_t sequence,
                                                           std::size_t maximum_hits) {
    constexpr int layers = 8;
    constexpr int strips = 32;
    // One frontend/MIDAS event represents one completed hardware time group.
    // Three consecutive groups share a generated decay-chain geometry so the
    // stream is realistic, but no online component needs to event-build them.
    const auto zero_based_sequence = sequence == 0 ? 0 : sequence - 1;
    const auto chain_sequence = zero_based_sequence / 3;
    const auto phase = static_cast<int>(zero_based_sequence % 3);
    const auto seed = SyntheticSignal::seed(0x41544152ULL, chain_sequence, 0);
    const auto timestamp_base = static_cast<double>(chain_sequence) * 10'000.0;
    const auto pion_stop_layer = 4 + static_cast<int>(3.0 * SyntheticSignal::uniform(seed + 1U));
    const auto pion_x0 = 10.0 + 12.0 * SyntheticSignal::uniform(seed + 2U);
    const auto pion_y0 = 10.0 + 12.0 * SyntheticSignal::uniform(seed + 3U);
    const auto pion_x_slope = SyntheticSignal::noise(seed + 4U, 0.22);
    const auto pion_y_slope = SyntheticSignal::noise(seed + 5U, 0.22);
    const auto pion_x_stop = pion_x0 + pion_x_slope * pion_stop_layer;
    const auto pion_y_stop = pion_y0 + pion_y_slope * pion_stop_layer;

    std::vector<OnlineAtarHit> hits;
    hits.reserve(maximum_hits);
    const auto add_track = [&](int first_layer, int last_layer, double x_at_first,
                               double y_at_first, double x_slope, double y_slope,
                               double group_time) {
        if (hits.size() >= maximum_hits)
            return;
        const auto direction = first_layer <= last_layer ? 1 : -1;
        for (auto layer = first_layer;; layer += direction) {
            const auto depth = static_cast<double>(layer - first_layer);
            const auto coordinate =
                layer % 2 == 0 ? x_at_first + x_slope * depth : y_at_first + y_slope * depth;
            const auto central_strip =
                std::clamp(static_cast<int>(std::lround(coordinate)), 0, strips - 1);
            const auto neighbor_direction = coordinate >= central_strip ? 1 : -1;
            hits.push_back({
                layer,
                central_strip,
                timestamp_base + group_time + std::abs(depth) * 0.8,
                1.0,
            });
            const auto neighbor_strip =
                std::clamp(central_strip + neighbor_direction, 0, strips - 1);
            if (hits.size() < maximum_hits && neighbor_strip != central_strip) {
                hits.push_back({
                    layer,
                    neighbor_strip,
                    timestamp_base + group_time + std::abs(depth) * 0.8 + 0.15,
                    0.32,
                });
            }
            if (hits.size() >= maximum_hits || layer == last_layer)
                break;
        }
    };

    // Build a coherent chain geometry, then emit only this record's phase.
    const auto muon_direction = SyntheticSignal::uniform(seed + 6U) < 0.5 ? -1 : 1;
    const auto muon_stop_layer = std::clamp(
        pion_stop_layer +
            muon_direction * (1 + static_cast<int>(2.0 * SyntheticSignal::uniform(seed + 7U))),
        0, layers - 1);
    const auto muon_x_slope = SyntheticSignal::noise(seed + 8U, 0.65);
    const auto muon_y_slope = SyntheticSignal::noise(seed + 9U, 0.65);
    const auto muon_depth = static_cast<double>(muon_stop_layer - pion_stop_layer);
    const auto positron_x0 = pion_x_stop + muon_x_slope * muon_depth;
    const auto positron_y0 = pion_y_stop + muon_y_slope * muon_depth;
    const auto positron_exit_layer = SyntheticSignal::uniform(seed + 10U) < 0.5 ? 0 : layers - 1;
    const auto positron_time = 2'200.0 + SyntheticSignal::noise(seed + 13U, 180.0);

    if (phase == 0) {
        // An incoming pion ranges out in the target.
        add_track(0, pion_stop_layer, pion_x0, pion_y0, pion_x_slope, pion_y_slope, 0.0);
    } else if (phase == 1) {
        // The short muon group starts at the generated pion stopping point.
        add_track(pion_stop_layer, muon_stop_layer, pion_x_stop, pion_y_stop, muon_x_slope,
                  muon_y_slope, 28.0);
    } else {
        // The later positron group starts at the generated muon stopping point.
        add_track(muon_stop_layer, positron_exit_layer, positron_x0, positron_y0,
                  SyntheticSignal::noise(seed + 11U, 1.25),
                  SyntheticSignal::noise(seed + 12U, 1.25), positron_time);
    }

    // Occasional coincident activity belongs to the same hardware time group.
    if (hits.size() < maximum_hits && SyntheticSignal::uniform(seed + 14U) < 0.12) {
        const auto group_time = phase == 0 ? 0.0 : (phase == 1 ? 28.0 : positron_time);
        add_track(0, layers - 1, 4.0 + 24.0 * SyntheticSignal::uniform(seed + 15U),
                  4.0 + 24.0 * SyntheticSignal::uniform(seed + 16U),
                  SyntheticSignal::noise(seed + 17U, 0.45),
                  SyntheticSignal::noise(seed + 18U, 0.45), group_time);
    }
    if (hits.size() > maximum_hits)
        hits.resize(maximum_hits);
    return hits;
}

} // namespace

SampicPayloadGenerator::SampicPayloadGenerator()
    : SampicPayloadGenerator(mode_from_environment(), dqm_mode_from_environment(),
                             wire::builder_mode(),
                             wire::number("ZMQ_RATE_TEST_DUMMY_CUT_EVERY", 0, 1000000),
                             wire::number("ZMQ_RATE_TEST_SAMPIC_GROUPS", 3, 1000),
                             wire::number("ZMQ_RATE_TEST_SAMPIC_FULL_OCCUPANCY", 0, 1)) {}
SampicPayloadGenerator::SampicPayloadGenerator(SampicSimulationMode mode)
    : SampicPayloadGenerator(mode, false) {}
SampicPayloadGenerator::SampicPayloadGenerator(SampicSimulationMode mode, bool online_dqm_mode,
                                               bool builder_mode, unsigned dummy_every, unsigned periodic_groups, bool full_occupancy)
    : mode_(mode), online_dqm_mode_(online_dqm_mode), builder_mode_(builder_mode),
      dummy_every_(dummy_every), periodic_groups_(periodic_groups), full_occupancy_(full_occupancy) {
    if (full_occupancy && !builder_mode)
        throw std::invalid_argument("Full two-crate occupancy requires builder mode");
    if (!periodic_groups || periodic_groups > 1000)
        throw std::invalid_argument("SAMPIC periodic groups must be in 1..1000");
    if (mode == SampicSimulationMode::vendor_passthrough)
        throw std::invalid_argument("Vendor raw transport is not simulated; use periodic_readout, "
                                    "time_grouping, default or external_gated_trigger");
    if (!builder_mode && dummy_every)
        throw std::invalid_argument("Dummy selection requires builder mode");
}
std::string_view SampicPayloadGenerator::detector_name() const noexcept { return "sampic"; }
std::vector<DetectorBank> SampicPayloadGenerator::generate(std::size_t requested_payload_bytes,
                                                           uint64_t sequence) const {
    using namespace wire;
    const auto capacity =
        std::clamp<std::size_t>(requested_payload_bytes / (builder_mode_ ? 188 : 186), 1, 40000);
    std::vector<OnlineAtarHit> hits;
    if (full_occupancy_) {
        for (size_t i = 0; i < std::min<size_t>(512, capacity); ++i)
            hits.push_back({int(i / 32), int(i % 32), double(sequence) * 10000 + double(i % 8), 1});
    } else if (online_dqm_mode_) {
        if (mode_ == SampicSimulationMode::periodic_readout) {
            // A readout window may contain several hardware-time groups.
            for (unsigned phase = 0; phase < periodic_groups_ && hits.size() < capacity; ++phase) {
                auto group = generate_online_atar_time_group(sequence * periodic_groups_ + phase + 1,
                                                             capacity - hits.size());
                hits.insert(hits.end(), group.begin(), group.end());
            }
        } else
            hits = generate_online_atar_time_group(sequence, capacity);
    } else
        for (size_t i = 0; i < capacity; ++i)
            hits.push_back({int(i % 8), int(i % 32), double(sequence) * 10000 + double(i % 8), 1});
    const bool rejected = builder_mode_ && dummy_every_ && sequence && sequence % dummy_every_ == 0;
    const auto kept = rejected ? 0 : hits.size();
    uint64_t start = sequence * 1000000, end = start + 1000000;
    if (mode_ == SampicSimulationMode::time_grouping && !hits.empty()) {
        const auto first = std::min_element(hits.begin(), hits.end(), [](const auto& a, const auto& b) {
            return a.time_nanoseconds < b.time_nanoseconds;
        });
        start = static_cast<uint64_t>(std::floor(first->time_nanoseconds));
        end = start + 20; // Hardware-time group, not the host readout interval.
    }
    DetectorBank data{{'B', 'D', '0', '0', '\0'}, {}}, metadata{{'S', 'H', '0', '0', '\0'}, {}};
    if (builder_mode_) {
        SBuilder h;
        h.hits = kept;
        h.start = start;
        h.end = end;
        append(data.bytes, h);
    } else {
        data.name = {'S', 'D', '0', '0', '\0'};
        SData h;
        h.hits = kept;
        append(data.bytes, h);
        SMetadataHeader m;
        m.hits = kept;
        append(metadata.bytes, m);
    }
    std::array<uint64_t, 2> per_crate{};
    for (size_t i = 0; i < hits.size(); ++i) {
        const auto& hit = hits[i];
        const int global = hit.layer * 32 + hit.strip;
        // Normal geometry fixture uses two FEBs/crate; full occupancy exercises four.
        const unsigned channels_per_crate = full_occupancy_ ? 256 : 128;
        const uint16_t crate = global / channels_per_crate;
        ++per_crate[crate];
        if (rejected)
            continue;
        SHit record;
        record.board = (global % channels_per_crate) / 64;
        record.channel = global % 64;
        record.hit = i;
        record.sampic = record.channel / 16;
        record.channel_index = record.channel % 16;
        record.cell = i % 64;
        record.first_cell = i % 64;
        record.timestamp_ns = hit.time_nanoseconds;
        const auto seed = SyntheticSignal::seed(0x53414d504943ULL, sequence, i);
        const auto onset = 17 + SyntheticSignal::trigger_jitter(seed, 1.25);
        const auto amplitude = std::clamp(
            hit.charge_fraction * (0.22 + SyntheticSignal::noise(seed + 3, 0.025)), 0.025, 0.35);
        const auto baseline = 0.70 + SyntheticSignal::noise(seed + 4, 0.012);
        for (size_t sample = 0; sample < 64; ++sample) {
            const auto pulse =
                SyntheticSignal::double_exponential_pulse(sample, onset, 1.0, 7.0, amplitude);
            const auto volts =
                baseline - pulse +
                SyntheticSignal::noise(
                    SyntheticSignal::seed(0x53414d504943ULL, sequence, i, sample), 0.004);
            record.waveform[sample] = std::lround(volts * 10000); // Corrected SDC1 units: 0.1 mV.
        }
        SMetadata m;
        m.physical_cell0_ns = hit.time_nanoseconds - 0.125;
        m.timestamp_a = sequence & 0x7fffffff;
        m.timestamp_b = m.timestamp_a;
        m.fpga = sequence * 64 + i;
        m.mask = uint64_t(1) << (i % 64);
        if (builder_mode_) {
            append(data.bytes, crate);
            append(data.bytes, record);
            append(data.bytes, m);
        } else { // Standalone mode uses a single crate, with four FEBs.
            record.board = global / 64;
            append(data.bytes, record);
            append(metadata.bytes, m);
        }
    }
    std::vector<DetectorBank> banks;
    banks.push_back(std::move(data));
    if (builder_mode_) {
        SCollector c;
        c.cycle = sequence;
        c.start = start;
        c.input_events = 2;
        c.input_hits = hits.size();
        c.output_hits = kept;
        c.selected = !rejected;
        c.rejected = rejected;
        DetectorBank bc{{'B', 'C', '0', '0', '\0'}, {}};
        append(bc.bytes, c);
        banks.push_back(std::move(bc));
        SSelectionHeader h;
        h.cycle = sequence;
        DetectorBank bs{{'B', 'S', '0', '0', '\0'}, {}};
        append(bs.bytes, h);
        Cut topology;
        std::strcpy(topology.id, "topology");
        topology.priority = 100;
        append(bs.bytes, topology);
        Cut dummy;
        std::strcpy(dummy.id, "dummy");
        dummy.enabled = dummy_every_ != 0;
        dummy.priority = 200;
        dummy.evaluated = dummy.enabled;
        dummy.modified = rejected;
        dummy.input = dummy.enabled ? hits.size() : 0;
        dummy.removed = rejected ? hits.size() : 0;
        append(bs.bytes, dummy);
        banks.push_back(std::move(bs));
        for (unsigned crate = 0; crate < 2; ++crate) {
            STiming timing;
            timing.cycle = sequence;
            timing.hits = per_crate[crate];
            timing.first = sequence;
            timing.last = sequence;
            DetectorBank bt{{'B', 'T', '0', char('0' + crate), '\0'}, {}};
            append(bt.bytes, timing);
            banks.push_back(std::move(bt));
        }
    } else {
        banks.push_back(std::move(metadata));
        DetectorBank st{{'S', 'T', '0', '0', '\0'}, {}};
        append(st.bytes, uint64_t(start));
        append(st.bytes, uint32_t(kept));
        append(st.bytes, uint32_t(1));
        for (unsigned i = 0; i < 10; ++i)
            append(st.bytes, uint32_t(0));
        banks.push_back(std::move(st));
        DetectorBank sc{{'S', 'C', '0', '0', '\0'}, {}};
        append(sc.bytes, uint64_t(start));
        append(sc.bytes, uint32_t(1));
        append(sc.bytes, uint32_t(kept));
        for (unsigned i = 0; i < 4; ++i)
            append(sc.bytes, uint32_t(0));
        if (mode_ != SampicSimulationMode::external_gated_trigger)
            banks.push_back(std::move(sc));
        if (mode_ == SampicSimulationMode::external_gated_trigger) {
            DetectorBank sg{{'S', 'G', '0', '0', '\0'}, {}};
            append(sg.bytes, uint32_t(sequence));
            append(sg.bytes, uint32_t(sequence + 10000));
            append(sg.bytes, uint32_t(0));
            append(sg.bytes, uint32_t(kept));
            append(sg.bytes, uint32_t(0));
            append(sg.bytes, double(start));
            append(sg.bytes, double(start));
            banks.push_back(std::move(sg));
        }
    }
    return banks;
}
} // namespace zmq_publisher::benchmarks
