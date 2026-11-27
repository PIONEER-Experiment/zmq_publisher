#include "sampic_payload_generator.h"
#include "hdsoc_payload_generator.h"
#include <catch2/catch_test_macros.hpp>
#include <algorithm>
#include <cstring>
#include <set>
#include <stdexcept>
using namespace zmq_publisher::benchmarks;
namespace {
const DetectorBank& bank(const std::vector<DetectorBank>& banks, const char* name) {
    const auto found = std::find_if(banks.begin(), banks.end(), [&](const auto& b) {
        return std::strcmp(b.name.data(), name) == 0;
    });
    if (found == banks.end())
        throw std::runtime_error(name);
    return *found;
}
template <class T> T read(const std::vector<std::byte>& bytes, size_t offset) {
    if (offset + sizeof(T) > bytes.size())
        throw std::runtime_error("truncated bank");
    T value;
    std::memcpy(&value, bytes.data() + offset, sizeof(value));
    return value;
}
} // namespace
TEST_CASE("SAMPIC builder output retains crate identity and compact corrected samples") {
    SampicPayloadGenerator generator(SampicSimulationMode::periodic_readout, true);
    const auto banks = generator.generate(16384, 7);
    const auto& data = bank(banks, "BD00").bytes;
    REQUIRE(read<uint16_t>(data, 4) == 4);
    const auto count = read<uint32_t>(data, 8);
    REQUIRE(data.size() == 28 + 188 * count);
    std::set<uint16_t> crates;
    std::set<int> time_groups;
    for (size_t i = 0; i < count; ++i) {
        const auto off = 28 + i * 188;
        crates.insert(read<uint16_t>(data, off));
        CHECK(read<uint8_t>(data, off + 2) < 2);
        CHECK(read<uint8_t>(data, off + 3) < 64);
        CHECK(read<uint8_t>(data, off + 10) == 64);
        CHECK(read<uint8_t>(data, off + 11) == 7);
        CHECK(read<int16_t>(data, off + 14) > 5000); // baseline near 0.7 V in 0.1 mV units
        time_groups.insert(int(read<double>(data, off + 148) / 20));
    }
    CHECK(crates == std::set<uint16_t>{0, 1});
    CHECK(time_groups.size() >= 3);
    CHECK(bank(banks, "BC00").bytes.size() == 128);
    CHECK(bank(banks, "BS00").bytes.size() == 168);
    CHECK(bank(banks, "BT00").bytes.size() == 128);
    CHECK(bank(banks, "BT01").bytes.size() == 128);
}
TEST_CASE("SAMPIC dummy cut retains the event envelope and accounts for removed hits") {
    SampicPayloadGenerator generator(SampicSimulationMode::periodic_readout, true, true, 2);
    const auto kept = generator.generate(16384, 1), cut = generator.generate(16384, 2);
    CHECK(bank(kept, "BD00").bytes.size() > 28);
    CHECK(bank(cut, "BD00").bytes.size() == 28);
    const auto& summary = bank(cut, "BS00").bytes;
    CHECK(read<uint64_t>(summary, 24 + 72 + 40) == 1);
    CHECK(read<uint64_t>(summary, 24 + 72 + 48) == 1);
    CHECK(read<uint64_t>(summary, 24 + 72 + 64) == read<uint64_t>(bank(cut, "BC00").bytes, 32));
}
TEST_CASE("Standalone SAMPIC uses SDC1 and metadata v2 rather than obsolete float hits") {
    const auto banks =
        SampicPayloadGenerator(SampicSimulationMode::time_grouping, true, false).generate(16384, 1);
    const auto& data = bank(banks, "SD00").bytes;
    CHECK(std::memcmp(data.data(), "SDC1", 4) == 0);
    CHECK(data.size() == 12 + 154 * read<uint32_t>(data, 8));
    CHECK(read<uint16_t>(bank(banks, "SH00").bytes, 0) == 2);
    CHECK(bank(banks, "ST00").bytes.size() == 56);
    CHECK(bank(banks, "SC00").bytes.size() == 32);
    CHECK_THROWS_AS(SampicPayloadGenerator(SampicSimulationMode::vendor_passthrough),
                    std::invalid_argument);
}
TEST_CASE("HDSoC builder contains complete waveforms from two boards and repeated cycle timing") {
    for (unsigned windows : {1u, 8u, 61u}) {
        const auto banks = HdsocPayloadGenerator(true, windows).generate(16384, 7);
        const auto& data = bank(banks, "HB00").bytes;
        REQUIRE(read<uint32_t>(data, 24) == 3);
        size_t offset = 32;
        std::set<uint16_t> boards;
        uint32_t total = 0;
        uint64_t cycles[2]{};
        for (unsigned i = 0; i < 3; ++i) {
            auto board = read<uint16_t>(data, offset);
            boards.insert(board);
            const auto nb = read<uint32_t>(data, offset + 4), nt = read<uint32_t>(data, offset + 8);
            offset += 12;
            CHECK(nt == 64);
            CHECK(read<uint8_t>(data, offset + 33) == windows);
            const auto packets = read<uint16_t>(data, offset + 34);
            total += packets;
            CHECK(packets % windows == 0);
            CHECK(nb == 38 + packets * 80);
            for (unsigned p = 0; p < packets; ++p) {
                CHECK(read<uint16_t>(data, offset + 36 + p * 80 + 8) ==
                      0); // old firmware logical field
                CHECK(read<uint16_t>(data, offset + 36 + p * 80 + 10) == p % windows);
            }
            cycles[board] = read<uint64_t>(data, offset + nb);
            offset += nb + nt;
        }
        CHECK(offset == data.size());
        CHECK(boards == std::set<uint16_t>{0, 1});
        CHECK(total == read<uint32_t>(data, 28));
        CHECK(cycles[0] == 7);
        CHECK(cycles[1] == 7);
        CHECK(bank(banks, "HC00").bytes.size() == 80);
        CHECK(bank(banks, "HS00").bytes.size() == 88);
    }
}
TEST_CASE("HDSoC selection removes source data but retains empty builder banks") {
    const auto banks = HdsocPayloadGenerator(true, 61, 1).generate(16384, 3);
    CHECK(bank(banks, "HB00").bytes.size() == 32);
    CHECK(read<uint64_t>(bank(banks, "HC00").bytes, 48) == 0);
    CHECK(read<uint64_t>(bank(banks, "HS00").bytes, 64) == 3);
    const auto standalone = HdsocPayloadGenerator(false, 61).generate(16384, 3);
    CHECK(bank(standalone, "HD00").bytes.size() > 38);
    CHECK(bank(standalone, "HT00").bytes.size() == 64);
    CHECK_THROWS_AS(HdsocPayloadGenerator(true, 0), std::invalid_argument);
    CHECK_THROWS_AS(HdsocPayloadGenerator(true, 62), std::invalid_argument);
}

TEST_CASE("Dense SAMPIC windows honor the compact-hit capacity") {
    SampicPayloadGenerator generator(SampicSimulationMode::periodic_readout, true, true, 0, 64);
    const auto banks = generator.generate(37600, 3);
    CHECK(read<uint32_t>(bank(banks, "BD00").bytes, 8) == 200);
    CHECK(bank(banks, "BD00").bytes.size() == 28 + 200 * 188);
    CHECK_THROWS_AS(SampicPayloadGenerator(SampicSimulationMode::periodic_readout, true, true, 0, 0), std::invalid_argument);
}

TEST_CASE("Full SAMPIC occupancy covers all 512 channel identities across two crates") {
    SampicPayloadGenerator generator(SampicSimulationMode::periodic_readout, true, true, 0, 3,
                                     true);
    const auto banks = generator.generate(512 * 188, 1);
    const auto& data = bank(banks, "BD00").bytes;
    REQUIRE(read<uint32_t>(data, 8) == 512);
    std::set<unsigned> channels;
    for (unsigned i = 0; i < 512; ++i) {
        const auto offset = 28 + i * 188;
        channels.insert(read<uint16_t>(data, offset) * 256 + read<uint8_t>(data, offset + 2) * 64 +
                        read<uint8_t>(data, offset + 3));
    }
    CHECK(channels.size() == 512);
    CHECK(*channels.rbegin() == 511);
}
