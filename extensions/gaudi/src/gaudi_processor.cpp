#include "zmq_publisher/extensions/gaudi/gaudi_processor.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <ctime>
#include <nlohmann/json.hpp>
#include <optional>
#include <stdexcept>
#include <utility>

namespace zmq_publisher::gaudi {

std::mutex GaudiProcessor::instance_mutex_;
bool GaudiProcessor::instance_active_ = false;
GaudiProcessor *GaudiProcessor::transition_owner_ = nullptr;

GaudiProcessor::GaudiProcessor(const GaudiProcessorConfig &config)
    : receiver_(MidasReceiver::getInstance()),
      sidecar_(config.launcher(), config.job_options(), config.socket_path(),
               std::chrono::milliseconds(config.startup_timeout_ms())),
      client_(config.socket_path(), std::chrono::milliseconds(config.connect_timeout_ms()),
              std::chrono::milliseconds(config.request_timeout_ms())),
      events_per_request_(config.events_per_request()),
      maximum_batch_bytes_(config.maximum_batch_bytes()),
      publish_every_events_(config.publish_every_events()),
      publish_every_(config.publish_every_ms()), reset_on_run_(config.reset_on_run()) {
    {
        std::lock_guard lock(instance_mutex_);
        if (instance_active_) {
            throw std::runtime_error("Only one MIDAS-to-Gaudi processor may be active");
        }
        instance_active_ = true;
    }
    try {
        MidasReceiverConfig receiver_config;
        receiver_config.host = config.host();
        receiver_config.experiment = config.experiment();
        receiver_config.bufferName = config.buffer_name();
        receiver_config.clientName = config.client_name();
        receiver_config.eventID = config.event_id();
        receiver_config.getAllEvents = config.get_all_events();
        receiver_config.maxBufferSize = config.buffer_size();
        receiver_config.readCacheSizeBytes = config.read_cache_size_bytes();
        receiver_config.cmYieldTimeout = config.yield_timeout_ms();
        receiver_config.transitionRegistrations = {{TR_START, 100, begin_run},
                                                   {TR_STOP, 900, end_run}};
        transition_owner_ = this;
        receiver_.init(receiver_config);
        receiver_.start();
        initialized_ = true;
        const auto initial =
            nlohmann::json{{"action", "configure"}, {"reset-on-run", reset_on_run_}}.dump();
        client_.process_batch(
            {{reinterpret_cast<const std::byte *>(initial.data()), initial.size(), false, true}});
        if (config.control_port()) {
            control_ = std::make_unique<PublisherControl>(config.control_port());
            control_->status({{"settings", settings()},
                              {"completed-command", 0},
                              {"last-error", ""},
                              {"run-state", "waiting"}});
        }
        // A publisher may attach after the DAQ run has already started.
        HNDLE database = 0;
        if (cm_get_experiment_database(&database, nullptr) == CM_SUCCESS && database) {
            INT state = 0, run = 0, size = sizeof(INT);
            db_get_value(database, 0, "/Runinfo/State", &state, &size, TID_INT, FALSE);
            size = sizeof(INT);
            db_get_value(database, 0, "/Runinfo/Run number", &run, &size, TID_INT, FALSE);
            if (control_)
                control_->status({{"run-number", run},
                                  {"run-state", state == STATE_RUNNING ? "running" : "stopped"}});
            bool boundary_pending;
            {
                std::lock_guard lock(boundary_mutex_);
                boundary_pending = !boundaries_.empty();
            }
            if (state == STATE_RUNNING && !boundary_pending) {
                char error[256]{};
                if (enqueue_transition(true, run, error, true) != SUCCESS)
                    throw std::runtime_error(error);
            }
        }
    } catch (...) {
        if (initialized_) {
            receiver_.stop();
            initialized_ = false;
        }
        transition_owner_ = nullptr;
        std::lock_guard lock(instance_mutex_);
        instance_active_ = false;
        throw;
    }
}

GaudiProcessor::~GaudiProcessor() {
    control_.reset();
    if (initialized_) {
        receiver_.setEventAvailableCallback({});
        receiver_.stop();
    }
    transition_owner_ = nullptr;
    std::lock_guard lock(instance_mutex_);
    instance_active_ = false;
}

bool GaudiProcessor::is_ready() const { return initialized_; }

bool GaudiProcessor::has_pending_work() const {
    std::lock_guard lock(boundary_mutex_);
    return !boundaries_.empty() || (control_ && control_->pending()) ||
           receiver_.pendingEventCount() != 0;
}

bool GaudiProcessor::set_wakeup_handler(WakeupHandler handler) {
    {
        std::lock_guard lock(boundary_mutex_);
        wakeup_ = handler;
    }
    if (control_)
        control_->set_wakeup(handler);
    receiver_.setEventAvailableCallback(std::move(handler));
    return true;
}

INT GaudiProcessor::begin_run(INT run, char *error) {
    return transition_owner_ ? transition_owner_->enqueue_transition(true, run, error) : SUCCESS;
}
INT GaudiProcessor::end_run(INT run, char *error) {
    return transition_owner_ ? transition_owner_->enqueue_transition(false, run, error) : SUCCESS;
}
INT GaudiProcessor::enqueue_transition(bool begin, INT run, char *error, bool initial) {
    try {
        // Stop runs after frontend stop/flush (priority 900). Drain the MIDAS
        // read cache before recording the barrier; never discard queued events.
        if (!begin)
            while (bm_poll_event() == BM_SUCCESS) {
            }
        const auto odb = begin ? receiver_.getOdb() : std::string{};
        EVENT_HEADER header{};
        header.event_id = begin ? 0x8000 : 0x8001;
        header.serial_number = run;
        header.time_stamp = std::time(nullptr);
        header.data_size = odb.size();
        std::vector<std::byte> bytes(sizeof(header) + odb.size());
        std::memcpy(bytes.data(), &header, sizeof(header));
        if (!odb.empty())
            std::memcpy(bytes.data() + sizeof(header), odb.data(), odb.size());
        auto event = std::make_shared<MidasReceiver::TimedEvent>(bytes.data(), bytes.size());
        event->dequeuedSteadyTimestamp = std::chrono::steady_clock::now();
        WakeupHandler wakeup;
        {
            std::lock_guard lock(boundary_mutex_);
            boundaries_.push_back(
                {initial ? 0 : receiver_.statistics().eventsReceived, std::move(event)});
            wakeup = wakeup_;
        }
        if (wakeup)
            wakeup();
        return SUCCESS;
    } catch (const std::exception &e) {
        if (error)
            std::strncpy(error, e.what(), 255);
        return SS_ABORT;
    }
}

nlohmann::json GaudiProcessor::settings() const {
    return {{"every-ms", publish_every_.count()},
            {"every-events", publish_every_events_},
            {"reset-on-run", reset_on_run_}};
}

std::vector<OutputMessage> GaudiProcessor::process_controls() {
    std::vector<OutputMessage> output;
    if (!control_)
        return output;
    for (int processed = 0; processed < 32; ++processed) {
        auto command = control_->take();
        if (command.is_null())
            break;
        try {
            auto sidecar_command = command;
            sidecar_command.erase("id");
            sidecar_command.erase("every-ms");
            sidecar_command.erase("every-events");
            const auto body = sidecar_command.dump();
            auto responses = client_.process_batch(
                {{reinterpret_cast<const std::byte *>(body.data()), body.size(), false, true}});
            if (command.at("action") == "configure") {
                reset_on_run_ = command.at("reset-on-run").get<bool>();
                publish_every_ = std::chrono::milliseconds(command.at("every-ms").get<int>());
                publish_every_events_ = command.at("every-events").get<std::uint64_t>();
                events_since_publication_ = 0;
            }
            for (auto &product : responses.front().products)
                output.emplace_back(std::move(product.payload), std::move(product.content_type),
                                    std::move(product.schema));
            const auto metadata = nlohmann::json::parse(responses.front().metadata);
            nlohmann::json state{
                {"histogram-epoch", metadata.value("monitoring-epoch", std::string{})}};
            if (metadata.contains("reset-targets"))
                state["reset-targets"] = metadata.at("reset-targets");
            if (!responses.front().products.empty())
                state["last-publication-unix-ms"] =
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::system_clock::now().time_since_epoch())
                        .count();
            control_->status(std::move(state));
            control_->complete(command, settings());
        } catch (const std::exception &e) {
            control_->complete(command, settings(), e.what());
        }
    }
    return output;
}

ProcessResult GaudiProcessor::process() {
    const auto status_now = std::chrono::steady_clock::now();
    if (control_ && status_now - last_status_update_ >= std::chrono::milliseconds(250)) {
        const auto stats = receiver_.statistics();
        control_->status({{"receiver-queue-depth", stats.queueDepth},
                          {"receiver-dropped-events", stats.eventsDropped},
                          {"processed-events", processed_events_}});
        last_status_update_ = status_now;
    }
    auto control_output = process_controls();
    if (!control_output.empty())
        return ProcessResult::produced(std::move(control_output));
    std::vector<std::shared_ptr<MidasReceiver::TimedEvent>> events;
    bool boundary = false;
    {
        std::lock_guard lock(boundary_mutex_);
        std::size_t count = events_per_request_;
        if (!boundaries_.empty()) {
            if (processed_events_ >= boundaries_.front().after) {
                events.push_back(std::move(boundaries_.front().event));
                boundaries_.pop_front();
                boundary = true;
            } else
                count =
                    std::min<std::uint64_t>(count, boundaries_.front().after - processed_events_);
        }
        if (!boundary)
            events = receiver_.takeEvents(count);
    }
    if (!boundary)
        processed_events_ += events.size();
    if (events.empty())
        return ProcessResult::idle();

    std::optional<std::size_t> last_data_event;
    auto event_publication_counter = events_since_publication_;
    std::vector<bool> publish_event(events.size(), false);
    for (std::size_t index = 0; index < events.size(); ++index) {
        const auto event_id = events[index]->event.event_id;
        if (event_id < 0x8000) {
            last_data_event = index;
            ++event_publication_counter;
            if (publish_every_events_ != 0 && event_publication_counter >= publish_every_events_) {
                publish_event[index] = true;
                event_publication_counter = 0;
            }
        }
    }
    const auto now = std::chrono::steady_clock::now();
    const bool time_publication_due =
        publish_every_.count() != 0 && now - last_publication_ >= publish_every_;
    if (time_publication_due && last_data_event.has_value()) {
        publish_event[*last_data_event] = true;
        event_publication_counter = 0;
    }

    std::vector<GaudiResponse> responses;
    responses.reserve(events.size());
    for (std::size_t begin = 0; begin < events.size();) {
        std::size_t end = begin;
        std::size_t batch_bytes = 0;
        std::vector<GaudiEventRequest> requests;
        while (end < events.size()) {
            const auto &bytes = events[end]->event.data;
            if (end != begin && batch_bytes + bytes.size() > maximum_batch_bytes_)
                break;
            requests.push_back({reinterpret_cast<const std::byte *>(bytes.data()), bytes.size(),
                                publish_event[end]});
            batch_bytes += bytes.size();
            ++end;
        }
        auto batch_responses = client_.process_batch(requests);
        for (auto &response : batch_responses) {
            responses.push_back(std::move(response));
        }
        begin = end;
    }

    events_since_publication_ = event_publication_counter;
    if (std::find(publish_event.begin(), publish_event.end(), true) != publish_event.end()) {
        last_publication_ = now;
    }

    std::vector<OutputMessage> output;
    output.reserve(2);
    for (std::size_t index = 0; index < events.size(); ++index) {
        const auto &timed_event = events[index];
        const auto &bytes = timed_event->event.data;
        auto &response = responses[index];
        if (control_ &&
            (timed_event->event.event_id == 0x8000 || timed_event->event.event_id == 0x8001))
            control_->status(
                {{"run-state", timed_event->event.event_id == 0x8000 ? "running" : "stopped"},
                 {"run-number", timed_event->event.serial_number}});
        const auto metadata = nlohmann::json::parse(response.metadata);
        for (auto &product : response.products) {
            OutputMessage message(std::move(product.payload), std::move(product.content_type),
                                  std::move(product.schema));
            message.add_timing_marker("midas-receiver", timed_event->steadyTimestamp);
            message.add_timing_marker("midas-processor-dequeued",
                                      timed_event->dequeuedSteadyTimestamp);
            message.add_timing_marker("gaudi-analysis-completed", std::chrono::steady_clock::now());
            message.set_numeric_attribute("midas.event-id", timed_event->event.event_id);
            message.set_numeric_attribute("midas.serial-number", timed_event->event.serial_number);
            message.set_numeric_attribute("midas.event-bytes", bytes.size());
            message.set_numeric_attribute("gaudi.client.request-send-ns",
                                          response.timing.request_send_nanoseconds);
            message.set_numeric_attribute("gaudi.client.response-wait-ns",
                                          response.timing.response_wait_nanoseconds);
            message.set_numeric_attribute("gaudi.client.response-receive-ns",
                                          response.timing.response_receive_nanoseconds);
            message.set_numeric_attribute("gaudi.client.round-trip-ns",
                                          response.timing.round_trip_nanoseconds);
            const auto timing = metadata.value("timing-ns", nlohmann::json::object());
            for (const auto &[source, destination] :
                 {std::pair{"socket-receive", "gaudi.sidecar.socket-receive-ns"},
                  std::pair{"midas-parse", "gaudi.sidecar.midas-parse-ns"},
                  std::pair{"pipeline", "gaudi.sidecar.pipeline-ns"},
                  std::pair{"serialization", "gaudi.sidecar.serialization-ns"}}) {
                if (timing.contains(source)) {
                    message.set_numeric_attribute(destination,
                                                  timing.at(source).get<std::int64_t>());
                }
            }
            const auto algorithm_timings =
                metadata.value("algorithm-timing-ns", nlohmann::json::object());
            for (const auto &[algorithm, value] : algorithm_timings.items()) {
                if (value.is_number_integer()) {
                    message.set_numeric_attribute("gaudi.algorithm." + algorithm + "-ns",
                                                  value.get<std::int64_t>());
                }
            }
            for (const auto &key :
                 {"algorithm-total-timing-ns", "stage-total-timing-ns", "processed-bank-counts"}) {
                const auto totals = metadata.value(key, nlohmann::json::object());
                for (const auto &[name, value] : totals.items()) {
                    if (value.is_number_integer())
                        message.set_numeric_attribute(std::string("gaudi.total.") + key + "." +
                                                          name,
                                                      value.get<std::int64_t>());
                }
            }
            if (metadata.contains("processed-events"))
                message.set_numeric_attribute("gaudi.total.processed-events",
                                              metadata.at("processed-events").get<std::uint64_t>());
            output.push_back(std::move(message));
        }
    }
    if (!output.empty()) {
        const auto statistics = receiver_.statistics();
        if (control_) {
            const auto last_metadata = nlohmann::json::parse(responses.back().metadata);
            control_->status(
                {{"histogram-epoch", last_metadata.value("monitoring-epoch", std::string{})},
                 {"receiver-queue-depth", statistics.queueDepth},
                 {"receiver-dropped-events", statistics.eventsDropped},
                 {"last-publication-unix-ms",
                  std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::system_clock::now().time_since_epoch())
                      .count()}});
        }
        auto &last = output.back();
        last.set_numeric_attribute("midas-receiver.events-received", statistics.eventsReceived);
        last.set_numeric_attribute("midas-receiver.events-consumed", statistics.eventsConsumed);
        last.set_numeric_attribute("midas-receiver.events-dropped", statistics.eventsDropped);
        last.set_numeric_attribute("midas-receiver.queue-depth", statistics.queueDepth);
        last.set_numeric_attribute("midas-receiver.batch-queue-depth",
                                   events.front()->queueDepthAtDequeue);
        last.set_numeric_attribute("midas-receiver.queue-high-watermark",
                                   statistics.queueHighWatermark);
        last.set_numeric_attribute("midas-receiver.total-queue-latency-ns",
                                   statistics.totalQueueLatencyNanoseconds);
    }
    return output.empty() ? ProcessResult::processed(events.size())
                          : ProcessResult::produced(std::move(output), events.size());
}

} // namespace zmq_publisher::gaudi
