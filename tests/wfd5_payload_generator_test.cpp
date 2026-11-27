#include "wfd5_payload_generator.h"
#include <catch2/catch_test_macros.hpp>
#include <cstring>
#include <endian.h>
#include <stdexcept>
using namespace zmq_publisher::benchmarks;
TEST_CASE("WFD5 high-occupancy fixtures contain complete fixed-length waveforms") {
    Wfd5PayloadGenerator generator(256);
    const auto banks = generator.generate(211272, 9);
    const auto& bytes = banks.front().bytes;
    REQUIRE(bytes.size() == 211272);
    auto word = [&](size_t offset) { uint64_t v; std::memcpy(&v, bytes.data()+offset, 8); return be64toh(v); };
    CHECK(((word(24) >> 12) & 0xfff) == 400);
    for (unsigned i = 0; i < 400; ++i) CHECK((word(40 + i * 528) & 0x3fff) == 32);
    CHECK_THROWS_AS(Wfd5PayloadGenerator(255), std::invalid_argument);
}
