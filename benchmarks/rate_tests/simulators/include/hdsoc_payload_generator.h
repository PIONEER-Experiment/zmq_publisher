#pragma once

#include "detector_payload_generator.h"

namespace zmq_publisher::benchmarks {

class HdsocPayloadGenerator final : public DetectorPayloadGenerator {
public:
    HdsocPayloadGenerator();
    explicit HdsocPayloadGenerator(bool builder_mode, unsigned windows = 8,
                                   unsigned dummy_every = 0);
    [[nodiscard]] std::string_view detector_name() const noexcept override;
    [[nodiscard]] std::vector<DetectorBank> generate(std::size_t requested_payload_bytes,
                                                     std::uint64_t sequence) const override;

private:
    bool builder_mode_;
    unsigned windows_;
    unsigned dummy_every_;
};

} // namespace zmq_publisher::benchmarks
