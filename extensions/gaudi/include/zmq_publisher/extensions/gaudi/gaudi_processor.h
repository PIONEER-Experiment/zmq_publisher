#pragma once

#include "MidasReceiver.h"
#include "zmq_publisher/extensions/gaudi/gaudi_client.h"
#include "zmq_publisher/extensions/gaudi/gaudi_processor_config.h"
#include "zmq_publisher/extensions/gaudi/sidecar_process.h"
#include "zmq_publisher/processor/processor.h"

#include "zmq_publisher/extensions/gaudi/control/publisher_control.h"
#include <chrono>
#include <memory>
#include <mutex>

namespace zmq_publisher::gaudi {

class GaudiProcessor final : public Processor {
  public:
    explicit GaudiProcessor(const GaudiProcessorConfig &config);
    ~GaudiProcessor() override;

    ProcessResult process() override;
    bool is_ready() const override;
    bool has_pending_work() const override;
    bool set_wakeup_handler(WakeupHandler handler) override;

  private:
    static std::mutex instance_mutex_;
    static bool instance_active_;
    static GaudiProcessor *transition_owner_;
    static INT begin_run(INT run, char *error);
    static INT end_run(INT run, char *error);
    INT enqueue_transition(bool begin, INT run, char *error, bool initial = false);
    struct Boundary {
        std::uint64_t after;
        std::shared_ptr<MidasReceiver::TimedEvent> event;
    };
    mutable std::mutex boundary_mutex_;
    std::deque<Boundary> boundaries_;
    WakeupHandler wakeup_;
    std::uint64_t processed_events_ = 0;

    MidasReceiver &receiver_;
    SidecarProcess sidecar_;
    GaudiClient client_;
    std::size_t events_per_request_;
    std::size_t maximum_batch_bytes_;
    std::uint64_t publish_every_events_;
    std::chrono::milliseconds publish_every_;
    std::uint64_t events_since_publication_ = 0;
    std::chrono::steady_clock::time_point last_publication_ = std::chrono::steady_clock::now();
    bool reset_on_run_ = true;
    std::unique_ptr<PublisherControl> control_;
    nlohmann::json settings() const;
    std::vector<OutputMessage> process_controls();
    std::chrono::steady_clock::time_point last_status_update_{};
    bool initialized_ = false;
};

} // namespace zmq_publisher::gaudi
