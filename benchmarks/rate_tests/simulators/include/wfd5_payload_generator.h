#pragma once

#include "detector_payload_generator.h"

namespace zmq_publisher::benchmarks {

class Wfd5PayloadGenerator final : public DetectorPayloadGenerator {
public:
    Wfd5PayloadGenerator();
    explicit Wfd5PayloadGenerator(unsigned samples);
    [[nodiscard]] std::string_view detector_name() const noexcept override;
    [[nodiscard]] std::vector<DetectorBank> generate(
        std::size_t requested_payload_bytes,
        std::uint64_t sequence) const override;
private:
    unsigned samples_;
};

}  // namespace zmq_publisher::benchmarks

