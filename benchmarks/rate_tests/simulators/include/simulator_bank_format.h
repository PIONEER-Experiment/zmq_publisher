#pragma once
#include "detector_payload_generator.h"
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string_view>
#include <limits>
namespace zmq_publisher::benchmarks::wire {
#if __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "Simulator bank envelopes require little-endian host byte order"
#endif
template <class T> void append(std::vector<std::byte>& out, const T& value) {
    const auto offset = out.size();
    out.resize(offset + sizeof(T));
    std::memcpy(out.data() + offset, &value, sizeof(T));
}
inline void append_bytes(std::vector<std::byte>& out, const std::vector<std::byte>& data) {
    out.insert(out.end(), data.begin(), data.end());
}
inline bool builder_mode() {
    const auto* value = std::getenv("ZMQ_RATE_TEST_BANK_MODE");
    if (!value || std::string_view(value) == "builder")
        return true;
    if (std::string_view(value) == "frontend")
        return false;
    throw std::invalid_argument("ZMQ_RATE_TEST_BANK_MODE must be builder or frontend");
}
inline unsigned number(const char* name, unsigned fallback, unsigned maximum) {
    const auto* value = std::getenv(name);
    if (!value)
        return fallback;
    char* end = nullptr;
    const auto n = std::strtoul(value, &end, 10);
    if (!*value || *value == '-' || *end || n > maximum)
        throw std::invalid_argument(name);
    return static_cast<unsigned>(n);
}
#pragma pack(push, 1)
struct SData {
    char magic[4] = {'S', 'D', 'C', '1'};
    uint16_t version = 1, size = 154;
    uint32_t hits = 0;
};
struct SHit {
    uint8_t board = 0, channel = 0;
    int32_t hit = 0;
    uint8_t sampic = 0, channel_index = 0, samples = 64, flags = 7, cell = 0, first_cell = 0;
    int16_t waveform[64]{};
    uint16_t raw_tot = 10;
    float tot_ns = 1;
    double timestamp_ns = 0;
};
struct SMetadata {
    double physical_cell0_ns = 0;
    int32_t timestamp_a = 0, timestamp_b = 0;
    uint64_t fpga = 0, mask = 0;
};
struct SMetadataHeader {
    uint16_t version = 2, size = 32;
    uint32_t hits = 0;
};
struct SBuilder {
    char magic[4] = {'S', 'E', 'B', '1'};
    uint16_t version = 4, reserved = 0;
    uint32_t hits = 0;
    uint64_t start = 0, end = 0;
};
struct SCollector {
    char magic[4] = {'B', 'C', 'T', '1'};
    uint16_t version = 1, size = 128;
    uint64_t cycle = 0, start = 0, input_events = 0, input_hits = 0, output_events = 1,
             output_hits = 0, selected = 0, rejected = 0, read_ns = 0, group_ns = 0, cuts_ns = 0,
             finalize_ns = 0, wait_ns = 0, total_ns = 0, flags = 0;
};
struct STiming {
    char magic[4] = {'B', 'T', 'S', '1'};
    uint16_t version = 1, size = 128;
    uint64_t cycle = 0, reads = 1, hits = 0, prepare = 0, read = 0, decode = 0, total = 0,
             prepare_max = 0, read_max = 0, decode_max = 0, total_max = 0, retries = 0,
             retries_max = 0, first = 0, last = 0;
};
struct SSelectionHeader {
    char magic[4] = {'B', 'S', 'S', '1'};
    uint16_t version = 1, size = 72;
    uint64_t cycle = 0;
    uint32_t count = 2, reserved = 0;
};
struct Cut {
    char id[32]{};
    uint32_t enabled = 0;
    int32_t priority = 0;
    uint64_t evaluated = 0, modified = 0, input = 0, removed = 0;
};
struct HBuilder {
    char magic[4] = {'H', 'E', 'B', '1'};
    uint16_t version = 1, flags = 0;
    uint64_t start = 0, end = 0;
    uint32_t sources = 0, packets = 0;
};
struct HSource {
    uint16_t board = 0, reserved = 0;
    uint32_t data = 0, timing = 0;
};
struct HCollector {
    char magic[4] = {'H', 'C', 'T', '1'};
    uint16_t version = 1, size = 80;
    uint64_t cycle = 0, start = 0, end = 0, input_events = 0, input_packets = 0, output_events = 0,
             output_packets = 0, processing_ns = 0, flags = 0;
};
struct HSelection {
    char magic[4] = {'H', 'S', 'S', '1'};
    uint16_t version = 1, size = 88;
    uint64_t cycle = 0;
    Cut cut;
};
#pragma pack(pop)
static_assert(sizeof(SHit) == 154 && sizeof(SMetadata) == 32 && sizeof(SBuilder) == 28);
static_assert(sizeof(SCollector) == 128 && sizeof(STiming) == 128 && sizeof(Cut) == 72);
static_assert(sizeof(HBuilder) == 32 && sizeof(HSource) == 12 && sizeof(HCollector) == 80 &&
              sizeof(HSelection) == 88);
} // namespace zmq_publisher::benchmarks::wire
