# MIDAS-to-Gaudi extension

This optional plugin reads immutable MIDAS events and sends them over a
persistent Unix-domain socket to a Gaudi sidecar. Gaudi processes every event
but returns compact online products only when publication is due. The generic
publisher does not link against Gaudi, detector code, or ROOT, and no process or
container is started per event.

## Build

Build the publisher plugin on the host:

```sh
./scripts/setup_env.sh --with-gaudi
./scripts/build.sh --overwrite --with-gaudi
ctest --test-dir build --output-on-failure
```

The build uses the sibling `../midas_receiver` checkout when present. Set
`MIDAS_RECEIVER_SOURCE` in `scripts/environment/.env.local` if it lives elsewhere.

The reusable Gaudi components live in `reco_testbeam/online_dqm`; the publisher
owns the build overlay and sidecar launcher. From the publisher checkout:

```sh
./extensions/gaudi/scripts/build_sidecar.sh
```

If the image is not cached yet, create it once with:

```sh
apptainer pull "$PIONEER_GAUDI_IMAGE" \
  docker://ghcr.io/pioneer-experiment/pioneer:latest-x86_64
```

If the host MIDAS package exports host ROOT/Conda paths, set
`PIONEER_GAUDI_MIDAS_SOURCE` in `scripts/environment/.env.local` to a MIDAS source
checkout with initialized submodules. `build_sidecar.sh` archives an isolated
writable source snapshot and builds a container-only MIDAS installation under
`.artifacts/gaudi-sidecar/midas-install`. `run_sidecar.sh` uses that same
installation. The host publisher/frontends still use the host `MIDASSYS`.
No user checkout or container image is modified.

The builder demo analyzes every event but publishes snapshots on a 1-second
cadence (`publication.every-events=0`, `publication.every-ms=1000`). This prevents
full plot serialization frequency from growing with acquisition rate. Event-
count publication remains available for other configurations.

## Run

Normally the publisher owns the sidecar lifecycle through `sidecar.launcher`
and `sidecar.job-options`, so start only the publisher:

```sh
./scripts/run.sh --config config/examples/gaudi.json
```

For a persistent, manually managed sidecar, omit those two configuration fields
and run:

```sh
./extensions/gaudi/scripts/run_sidecar.sh \
  --job-options config/gaudi/online_pipeline.py
```

The Unix socket defaults to `/tmp/pioneer-gaudi.sock`. Override it with
`PIONEER_GAUDI_SOCKET` for the sidecar and the matching `socket-path` in the
publisher configuration. A Unix socket avoids TCP framing overhead and permits
the host and Apptainer process to share the same kernel buffers.

## Full mixed-detector test

Build the sidecar once from the publisher checkout:

```sh
./extensions/gaudi/scripts/build_sidecar.sh
```

Build the publisher and all four simulator frontends:

```sh
cd /home/jack/cpp_projects/midas_stuff/midas_publisher
./scripts/setup_env.sh --with-gaudi --with-benchmarks
./scripts/build.sh --with-midas --with-gaudi --with-simulators
```

In separate terminals, start the gateway and frontend:

```sh
cd /home/jack/cpp_projects/dqm_gateway
./scripts/build.sh
./scripts/run.sh
```

```sh
cd /home/jack/large_projects/DQM_webpage/frontend
npm install
npm start
```

Then run a 60-second mixed-buffer simulation. Each detector requests 100 Hz,
all events are processed by Gaudi, and display products are published every 100
events:

```sh
cd /home/jack/cpp_projects/midas_stuff/midas_publisher
.venv/bin/python benchmarks/rate_tests/run_rate_tests.py \
  --detector all --duration 60 --warmup 1 \
  --scenario live:65536:10000 \
  --data-endpoint tcp://127.0.0.1:5555 \
  --metrics-endpoint tcp://127.0.0.1:5556 \
  --gaudi-socket /tmp/pioneer-gaudi-live.sock \
  --gaudi-launcher extensions/gaudi/scripts/run_sidecar.sh \
  --gaudi-job-options config/gaudi/online_pipeline.py \
  --events-per-retrieval 32 \
  --gaudi-publish-every-events 100 --gaudi-publish-every-ms 0
```

Open `http://127.0.0.1:3000`. The default dashboard requests one channel from
each detector through `/api/v1/waveforms`; its figure settings select another
module, submodule, or channel without increasing the payload sent to the page.
The benchmark PDF and Markdown report replace the prior contents of
`.artifacts/rate-tests/latest/`.

## Event routing and products

`PIMidasDecoder` dispatches banks independently, so detector frontends may write
separate events into one MIDAS buffer without event building:

- SAMPIC: `SDxx`, `STxx`, and `SCxx`;
- MUSIP: `Hddd`;
- HDSoC: `HDxx` and `HTxx`;
- WFD5: `CRxx`.

Missing detector banks are normal. Begin-run events update `PIODBHeader` and
publish a `pioneer-midas-odb-v1` control product plus reset products when
automatic reset is enabled; end-run events force a final monitoring snapshot. A requested publication contains bounded `dqm-waveform-v1`
products for detector data present in the current event and, when enabled, one
`dqm-histogram-v1` cumulative histogram product.

The MUSIP benchmark sets `PIONEER_GAUDI_MUSIP_DEMO_GEOMETRY=1` to install
minimal synthetic geometry for its generated channels. Do not use this setting
for detector data; production jobs must provide the real `GeoHeader`. The
existing MUSIP unpacker is unchanged.

The processor configuration deliberately separates ingestion from publication:

```json
"processing": {
  "events-per-request": 32,
  "maximum-batch-bytes": 16777216
},
"publication": {
  "every-events": 10000,
  "every-ms": 1000
}
```

`events-per-request` bounds how many events the processor drains from MIDAS in
one scheduler call. The socket protocol then performs one ordered
request/response exchange per event. `every-events` and `every-ms` are
independent publication triggers; zero disables a trigger. Acknowledged events
count as processed work in telemetry even when no DQM product is published.

Publication products contain every available channel and sample. Set
`PIONEER_GAUDI_INCLUDE_HISTOGRAMS=0` to omit histogram snapshots. ROOT output is
intentionally absent from this online path; archival products belong to the
nearline pipeline.

The wire protocol is local, request/response, and versioned by the `PIGA0002`
and `PIGO0002` magic values. A response contains a typed product manifest plus
concatenated binary payloads. One persistent connection preserves event order;
the processor declares concurrency one and uses event-driven wakeup.

Successful products expose nanosecond timing attributes for rate studies:

- `gaudi.client.request-send-ns`, `response-wait-ns`, `response-receive-ns`,
  and `round-trip-ns` are measured by the publisher.
- `gaudi.sidecar.socket-receive-ns`, `midas-parse-ns`, `pipeline-ns`, and
  `serialization-ns` are measured inside the Gaudi process and returned in
  response metadata.
- `gaudi.algorithm.<instance>-ns` is supplied automatically by the Gaudi timing
  auditor for every configured pipeline algorithm.

Client request-send and sidecar socket-receive overlap and must not be added
together. The rate-test report accounts for this and reports remaining
unattributed response wait separately.

Publishing products expose sidecar cumulative profiling metadata as numeric
attributes under `gaudi.total.algorithm-total-timing-ns.*`,
`gaudi.total.stage-total-timing-ns.*` and `gaudi.total.processed-events`. Successful processed-bank counts use
`gaudi.total.processed-bank-counts.<bank-name>`.
These totals include non-publishing events; subtract snapshots to measure
aggregate stage costs rather than profiling only expensive publication requests.

## Publisher operator panel and run lifecycle

The operator panel belongs to this publisher process, separate from the MIDAS
DQM page and gateway. Enable it in a `midas-gaudi` processor's configuration:

```json
"control": { "port": 8090, "reset-on-run": true }
```

Open **http://127.0.0.1:8090/** on the publisher host. The demo enables it by
default. Omit `control.port` (or use zero) to disable HTTP; automatic run reset
still defaults on. Use a different port for another instance. For remote use,
forward this loopback port through SSH. The panel cannot bind to a public
interface. The DQM custom Pipeline controls tab now reaches this service through
the gateway. Every mutation requires `X-DQM-Password` (default `pioneer`) and
`X-DQM-Confirmed: true`, including writes from the legacy standalone panel.
Override the password using `PIONEER_DQM_CONTROL_PASSWORD` on both processes.
The browser never persists the password. Direct browser origins remain restricted
to the publisher itself; gateway forwarding is a loopback server request.

Supported live controls are publication cadence (`every-ms` / `every-events`),
`reset-on-run`, manual histogram reset, and registered source plot configuration. Changes are queued and acknowledged
only after the publisher applies them between processing batches. At least one
publication trigger must stay enabled. Reset works while the DAQ is stopped.
The toggle lasts for this publisher session; use the JSON setting to change its
startup default. Geometry, sampling period, algorithm selection and calibration
configuration still require a pipeline restart.

MIDAS START (priority 100) and STOP (priority 900) create ordered barriers after
all previously received data, including draining available MIDAS events at STOP.
The receiver dependency must support optional transition callbacks. An attached
publisher also loads the current run's ODB before processing its queued data.
STOP forces a final publication and leaves it visible. With the default policy,
Gaudi clears histogram counts and ATAR accumulators/history after sending that
final response. It does not send an empty snapshot to replace the completed run.
START invalidates retained views/baselines before new-run data; pause/resume and
logger subruns do not reset. Turning the policy off accumulates across runs.
Manual reset uses the same operation. Booked histogram axes remain unchanged;
unbooked adaptive-range calibration samples are cleared. Histogram handles stay
valid and slot-local pending fills are drained before resetting ROOT objects.

The sidecar tags products with a process-instance/reset-generation epoch and
emits `pioneer-dqm-reset-v1`. The gateway clears retained monitoring views and
histogram baselines on a newer epoch and rejects older-generation snapshots.
All components must be updated together for the control protocol (request flag
2) and `IPIMidasOnlineSvc` interface v5 and `IPIOnlineHistogramSvc` interface v4. A reset affects the monitoring namespace
served by this gateway; use separate gateways for independent pipelines.

### Selecting histograms and publication modes

The panel is a control/status view: run state, publication cadence/freshness,
receiver queue depth and dropped events are shown as cards. Connection details
are collapsed by default. Publication mode is selected explicitly: **Time
interval**, **Event count** (received MIDAS data events), or **Whichever comes
first**. Only applicable positive-value fields are displayed. These modes map to
the existing `every-ms` / `every-events` configuration; zero is an internal
"disabled trigger" value, not an operator setting shown by the panel.

The histogram list comes from Gaudi registration, not from the DQM viewer:
`PIOnlineHistogramSvc` supplies booked ROOT histogram paths, and cumulative ATAR
algorithms expose named reset hooks. Search and select targets, then use **Reset
selected**; **Reset all monitoring** still clears all histograms/history. The list
refreshes while the operator page is open, and **Refresh list** requests it now.
A histogram appears after it has been booked (adaptive histograms book after
range calibration). Live settings still require **Apply settings**.

Selected resets preserve the global monitoring epoch and other histograms,
monitoring views and baselines. Per-target `reset-generation` fields and scoped
reset markers keep earlier snapshots from restoring cleared data. Unknown target
IDs reject the entire selection. Full resets still advance the global epoch.
The operator API supports `POST /api/reset` with `{"targets":["histogram:PATH",
"atar:occupancy"]}`; an empty object resets all. `POST /api/catalog` refreshes
registration, and `GET /api/targets` reads its cached list. Writes require the
page token as before. Command receipts are bounded and identified individually,
so catalog refreshes cannot hide a failed operator command.

### Live source plot configuration

`POST /api/plot` accepts `{"target":"histogram:PATH","configuration":{"bins":64,
"minimum":0,"maximum":1}}` (plus the password/confirmation headers). Catalog
entries expose `configuration` only for supported plots; other entries use null.
The command is validated and applied by Gaudi between events. Applying settings
resets that target, increments its generation, and publishes a scoped reset marker
and updated histogram snapshot. Other plots retain their counts. No previous
samples are rebinned or recovered. Rejected configurations leave the plot unchanged.

Supported settings: ROOT 1D bins/ranges (1..4096 bins); ATAR 2D X/Y bins and
ranges (at most 1048576 cells), rolling-event limits (0 = cumulative); multiplicity
bins/overflow limit (2..4096); baseline/noise long/recent/history-bin windows
(at most 10000 bins, minimum 1 ms resolution, maximum one day).
Settings persist across runs for this process, and restart reloads job defaults.
The read-only catalog endpoint requires no password or confirmation.

Grouped plot controls use one searchable detector/path tree for resets and
settings. Compatible selections share an editor; only edited fields are sent.
Mixed plot types can reset together but cannot share settings. Pulse-integral
bounds offer fixed limits or a fresh sample-based calibration with independent
lower/upper sigma widths (for example minus 2 sigma/plus 1 sigma). Other plots
retain their data. Batch controls support 4096 targets with a 1 MiB payload.
