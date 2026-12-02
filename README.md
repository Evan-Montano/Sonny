# Project Sonny

Sonny is an independently developed C++ market-data analysis and experimental forecasting system for SPY. It acquires historical quotes, builds compact one-second records and time-partitioned FAISS indexes, and compares incoming Webull quote windows with historical patterns. An FTXUI terminal interface controls setup and streaming, while a separate prediction loop generates and evaluates short-horizon forecasts.

The project is under active development. Its financial predictive usefulness has not been established. The measurements below describe engineering scale and one sandbox experiment; they do not establish trading profitability.

## Engineering Statistics

Collected **November 19, 2026** from the local artifacts and source available on that date.

| Metric | Verified value |
|---|---|
| Historical coverage | 2,272 stored sessions, February 17, 2017–November 10, 2026; not every exchange trading day |
| Binary historical records | **53,164,800** records; 23,400 per stored session; **4 bytes per record** |
| Historical candle corpus | **2.77 GiB** of text bid/ask OHLC data; excludes validation markers |
| Binary record storage | **202.81 MiB** of unnormalized signed midpoint deltas |
| FAISS index storage | **7.92 GiB**, 26 exact `IndexFlatL2` indexes for the 20-second window |
| Index organization | 13 half-hour intervals × magnitude/direction; 53,121,632 historical windows represented in each index family |
| Index metadata | **1.19 GiB** of location metadata, plus 2,733 bytes of normalization JSON |
| Selective loading | Current limit: 3 intervals, up to 6 indexes; observed in the supplied run |
| Development hardware constraint | Approximately 16 GB system RAM, as reported by the developer; runtime RSS is unmeasured |
| Experimental evaluation | 111 forecast anchors per match cap; horizons 1–5 seconds; **sandbox**, November 19, 2026 |
| Query latency / peak runtime RAM | Unavailable; current logs do not measure these |

Storage uses binary units (GiB = 2³⁰ bytes, MiB = 2²⁰ bytes). Disk sizes are file lengths, not RAM measurements.

## Features and Capabilities

- Historical Dukascopy SPY acquisition, tick decoding, one-second aggregation, validation, and recoverable daily file replacement.
- Binary midpoint-change records and independently normalized magnitude indexes.
- Exact nearest-neighbor search through FAISS, with selective half-hour loading and cross-segment ranking.
- TLS MQTT quote ingestion, signed HTTPS subscriptions, Protobuf decoding, and read-only Secret Service credential lookup.
- Live Webull and accelerated Dukascopy replay providers share rolling inputs, chronological forecast generation and evaluation.
- Configurable input windows: a uniform resolution or an ordered list of mixed-resolution segments (for example coarse history followed by one-second detail), with per-resolution magnitude normalization, elapsed-time direction weights and cutoff-specific training data.

## Architecture and Data Flow

```mermaid
flowchart TD
    A["Dukascopy hourly tick responses"] --> B["Validate and aggregate regular-session seconds"]
    B --> C["Text bid/ask candle corpus"]
    B --> D["Binary signed midpoint deltas"]
    D --> E["Two-pass half-hour index builder"]
    E --> F["Magnitude and direction FAISS indexes + metadata"]
    F --> G["Select and load nearby time intervals"]
    H["Webull MQTT / TLS + HTTPS subscription"] --> I["Protobuf quote decoder"]
    I --> J["One-second aggregator"]
    J --> K["Queue finalized seconds"]
    K --> L["Rolling input history and market clock"]
    D --> Q["Chronological evaluation-session replay"]
    Q --> L
    L --> M["Search, rank matches, construct forecasts"]
    G --> M
    D --> N["Pinned pre-cutoff historical records"]
    N --> M
    M --> O["Pending forecasts and horizon scoring"]
    L --> O
    M --> P["Asynchronous log queue / terminal UI"]
    O --> P
```

The entry point starts logging and the UI. Menu operations dispatch work away from the UI thread. The [runtime orchestrator](src/runtime/runtime.cpp) assembles aggregation, the shared window, and the prediction experiment. [CMakeLists.txt](CMakeLists.txt) separates common infrastructure, core indexing, network clients, Webull decoding, and runtime code into static-library targets linked into `sonny`.

| Component | Responsibility and source |
|---|---|
| Historical ingestion | [Dukascopy exporter](src/dukascopy/dukascopy.cpp): hourly HTTP responses → decoded ticks → regular-session candles and records |
| Network utilities | [CurlRequest](src/client/curlrequest.hpp) and [SimpleCurlWrapper](src/client/simplecurlwrapper.cpp): request ownership, response callbacks, TLS verification; optional browser subprocess |
| Settings | [ExperimentSettings](src/core/indexsettings.cpp): parses and validates `index_settings.json` into [IndexDefinition / IndexShape](src/core/inputconfig.hpp) before any operation starts |
| Window layout and features | [WindowLayout](src/core/windowlayout.hpp) (ordered segments → buckets) and [window features](src/core/windowfeatures.hpp): the single implementation of bucket displacements, magnitude and direction coordinates used by historical, live and offline paths |
| Index construction | [TrainingCorpus](src/core/training.cpp) (pinned corpus, two-pass build, manifest, verification), [Setup](src/core/setup.cpp), [normalization statistics](src/core/transformer.cpp), and [half-hour indexes](src/core/halfhourmultiindex.cpp) |
| Index selection | [SessionMultiIndex](src/core/sessionmultiindex.cpp): bounded resident segments, common-scale ranking, duplicate-window removal |
| Streaming | [Webull client](src/client/webullstream.cpp), [MQTT wrapper](src/client/mqttwrapper.cpp), and [Protobuf schema](proto/webull/marketdata.proto) |
| Live processing | [OneSecondAggregator](src/runtime/onesecondaggregator.cpp), [LiveInputWindow](src/runtime/liveinputwindow.cpp), and [PredictionExperiment](src/runtime/predictionexperiment.cpp) |
| Forecasts and evaluation | [Forecast construction](src/runtime/forecast.cpp), [historical cache](src/runtime/historicalrecordstore.cpp), and [PredictionAnalytics](src/runtime/predictionanalytics.cpp) |
| Observability | [Logger](src/common/logger.cpp) and [FTXUI interface](src/ui/ui.hpp) |

## Key Technical Design Decisions

Webull callbacks enqueue finalized records and continuity resets. The operation thread consumes them in order and owns the rolling history, indexes and pending forecasts. Replay supplies the same operation thread with records from a selected date in simulated market time.

**Bound index residency by time of day.** Historical windows are assigned to the half-hour in which they start. `SessionMultiIndex` selects a contiguous set around the live window's start interval and releases outgoing segments before loading replacements. A larger limit searches more of the historical session but uses more memory and exact-search work. This is a deliberate working-set control for development on a laptop with approximately 16 GB RAM, not an out-of-core FAISS search implementation.

**Keep the stored feature small and the search representations separate.** A record contains one float, `mid_delta`. Magnitude vectors use normalized absolute deltas; direction vectors use weighted signs. The full overlapping vectors are stored in FAISS, so indexes are much larger than the compact records. Separating these representations avoids cancellation when estimating the size of historical future moves; whether this improves forecasting requires evaluation.

**Make gaps and provenance visible.** Daily export checks, validation markers, missing-index handling, observed/unobserved live seconds, and configuration labels support diagnosis. Daily experiment logs include the configuration snapshot and pinned dataset identity.

## Historical Data and Storage

The [exporter](src/dukascopy/dukascopy.cpp) requests SPY tick data for the UTC hours intersecting **09:30–16:00 America/New_York**, following daylight-saving changes. It validates response arrays, timestamps, prices, multipliers, and tick continuity before producing 23,400 one-second candles. Quiet seconds carry the previous quote forward. Gaps longer than five minutes cause rejection; this heuristic cannot prove that the provider delivered every tick. An exchange holiday/early-close calendar is not implemented.

`storage/corpus/<date>.corpus` stores a daily multiplier and eight integer bid/ask OHLC columns. It is a derived candle corpus, not a raw-tick archive. `storage/records/<date>.rec` stores headerless native binary floats: the first delta is zero, and subsequent values are changes in the closing bid/ask midpoint. Each measured file is 93,600 bytes. Daily temporary files, backups, transaction markers, and fingerprints support recovery and reuse checks.

The `.rec` files remain signed and unnormalized. Normalized magnitudes are constructed during indexing; no separate normalized-record archive exists in this snapshot. The format assumes compatible float representation and endianness and has no embedded schema header. Source ticks, spreads, and volumes cannot be recovered from `.rec` alone.

## FAISS Indexing and Search

The builder pins the dates and contents of every eligible training record file in memory. Each half-hour has independent population statistics, per bucket resolution, for the absolute net displacement of a bucket starting at any eligible second. The two exact FAISS `IndexFlatL2` indexes store normalized magnitude and temporally weighted direction. Each one-second anchor uses contiguous buckets ending at the input endpoint. Newest trading days enter first to preserve the existing FAISS tie order.

### Input windows and vector construction

An input window is an ordered list of **segments**, oldest first. Each segment has a duration and a bucket resolution; the resolution must divide the duration. A uniform window (`window_seconds` + `resolution_seconds`) is simply a one-segment layout and goes through exactly the same code. The window duration is the sum of segment durations; the vector dimension is the sum of `duration / resolution` over the segments. For example `240s@12s + 40s@2s + 20s@1s` is a 300-second window with 20 + 20 + 20 = 60 coordinates.

**Time convention.** A window of W seconds anchored at time T holds W one-second records, oldest first; record k is the midpoint change over the half-open interval (T − (W − k), T − (W − k − 1)]. A bucket that starts at record offset o with resolution r therefore covers (T − (W − o), T − (W − o − r)], and its midpoint is W − o − r/2 seconds before T. Consecutive buckets share only a boundary instant: every record belongs to exactly one bucket, there are no gaps, and nothing after T is ever read. The historical future of a stored window starts immediately after its last record (record offset + W), and evaluation outcomes are always summed from one-second records starting at the anchor; they are never rounded to bucket boundaries.

**Bucket value.** Each bucket's value is its net signed midpoint displacement: the one-second deltas summed in order in double precision and rounded to float once. One function (`BucketDisplacement`) does this for both historical windows and live/offline queries, so identical inputs give bit-identical vectors.
- *Magnitude* coordinate: |net displacement|, z-scored with the half-hour's statistics for that bucket's resolution.
- *Direction* coordinate: sign(net displacement) ∈ {−1, 0, +1}, multiplied by √(temporal weight).

Moves that cancel inside a bucket contribute nothing to either feature. This is the existing semantics, kept deliberately.

**Normalization across resolutions.** A 12-second bucket naturally moves more than a 1-second bucket, so each resolution has its own mean and population standard deviation. They are computed over every possible bucket start of that width in the half-hour's training records (all strictly before the cutoff, so there is no look-ahead), and stored and query vectors are normalized with the same parameters. With one resolution this is exactly the previous behavior.

When several half-hours are searched together, magnitude distances are rescaled to one common scale by (σ_half-hour,r / σ_pooled,r)² per resolution r:
- *Uniform windows:* this is the previous single factor applied to the FAISS distance.
- *Mixed windows:* the factor differs per coordinate, so each returned candidate's distance is recomputed exactly from its stored vector.

FAISS still preselects the `query_results` nearest candidates within each half-hour using that half-hour's own unscaled distance. For mixed windows the preselection can therefore differ slightly from a search done directly in the common scale; the final ranking of the returned candidates is exact.

**Temporal weighting.** The weight of a direction coordinate decays with the real elapsed age of its bucket midpoint: w ∝ 2^(−age / half_life). Weights are rescaled so their mean over the coordinates equals `average_weight`, which keeps that field's meaning. Coordinates are multiplied by √w, because FAISS `IndexFlatL2` reports squared distances, so each coordinate then contributes w·(difference)². For uniform windows the midpoint ages differ from the previous end-of-bucket ages by a constant that cancels in the normalization, so weights and vectors are bit-identical to before. Magnitude coordinates are not temporally weighted.

**Double weighting.** Weights apply per coordinate, not per second. A finer segment has more coordinates per second, and in the supplied mixed layouts it is also the most recent, so it gains influence twice. This is intentional and is not compensated for; it is what a mixed layout expresses. Shares of total direction weight for the supplied layouts:

| Layout (half-life) | Segments (oldest → newest) | Share of window duration | Share of direction weight |
|---|---|---|---|
| Mixed 120s (30s) | 60s@6 · 20s@2 · 40s@1 | 50% · 17% · 33% | 4.4% · 10.4% · 85.2% |
| Mixed 300s (75s) | 240s@12 · 40s@2 · 20s@1 | 80% · 13% · 7% | 12.5% · 37.8% · 49.7% |
| Mixed 1800s (450s) | 1500s@60 · 240s@12 · 60s@4 | 83% · 13% · 3% | 17.2% · 42.7% · 40.1% |

Magnitude influence is simply each segment's share of coordinates (one third each for Mixed 300s).

In the supplied configuration, direction weight decays exponentially with age in seconds. Its mean across coordinates is 1.3, and each direction coordinate uses the square root of its weight. The magnitude search retains the pooled cross-segment distance scale. Each search requests up to 128 candidates per feature and segment and uses the existing nearest-neighbor ranking. Indexed windows must leave enough time for the full 180-second historical future in the same session.

## Live Runtime and Offline Runtime

The Webull sandbox client connects through TLS MQTT and a signed HTTPS subscription. It aggregates the last quote in each second, marks up to the configured number of carried seconds as unobserved, and resets continuity on longer gaps or unusable books. Offline Runtime reads a selected Dukascopy session one signed delta at a time. Its simulated New York clock advances without a wall-clock delay. Both paths use the same rolling window, per-configuration warm-up, segment selection, configured market-time cadence, forecasts and evaluation code.

Existing Dukascopy records contain a zero opening sentinel and no tick-presence flags. Replay uses the opening second as a baseline and treats each subsequent stored second as observed. A quiet carried-forward second therefore counts as observed in replay, while a corresponding Webull feed gap can make a live horizon incomplete. Replay cannot reconstruct Webull spread, packet arrivals, reconnects or within-second order from these files. If live search falls behind incoming data, the queue preserves anchor order and wall-clock availability can lag market time. Both modes use the regular weekday session clock. The historical exporter supplies full-length days and has no exchange holiday or early-close calendar.

## Forecasting Methodology and Evaluation

The historical future starts at the matched record offset plus the raw input duration. Magnitude forecasts average absolute cumulative historical moves using weights of `1 / (squared_distance + 1e-6)^2`. Separate direction matches vote with weights of `1 / (1 + squared_distance)`. The supplied match caps are 2, 4, 8, 16 and 32. Every forecast is finalized before the next observation enters the engine. Overlapping predictions accumulate their own subsequent seconds. The supplied reports cover 5, 10, 15, 30, 60, 90, 120 and 180 seconds. A gap, cancellation or session reset preserves mature horizons and marks horizons with missing observations incomplete.

The November 19 results below predate the held-out runtime change and used subsequent-observation evaluation. That log contains **one sandbox run, 09:37:26–09:47:17 as logged**, with 111 anchors and complete evaluations for each cap. All indexed location dates end November 10, before the log date. This supports evaluation against later stream observations, but the log lacks full payload timestamps/provenance to establish genuinely unseen **production** market data or independently exclude sandbox replay. No several-hour run is present in the available logs.

At the five-second horizon (111 samples per row, USD midpoint change):

| Match cap | Magnitude MAE¹ | Zero-move MAE | Signed forecast MAE | Direction accuracy |
|---|---:|---:|---:|---:|
| 8 | $0.065881 | $0.099955 | $0.119264 | 61/111 (54.95%) |
| 16 | $0.065825 | $0.099955 | $0.108449 | 66/111 (59.46%) |
| 32 | $0.063459 | $0.099955 | $0.111824 | 64/111 (57.66%) |

¹Magnitude MAE compares the separately logged estimated magnitude with the absolute observed move. Signed MAE includes directional mistakes. The majority-direction baseline at five seconds is 56/111 (**50.45%**), computed retrospectively from this sample.

Magnitude error is lower than the zero-move baseline in this sample; **signed forecast MAE is worse than that baseline for every tested cap and horizon**. A zero-magnitude baseline is weak; no constant historical-magnitude or persistence baseline was logged. The short sandbox run, related forecasts, configuration selection, and lack of transaction-cost/execution analysis prevent claims of reliable predictive advantage or profitability.

## Linux Build Instructions

I'm providing examples for **Fedora**, my favorite, and **Ubuntu / WSL Ubuntu**.

### 1. Install Dependencies

The optional browser HTTP backend uses Node.js and Playwright. The current Dukascopy call path constructs the wrapper with its default direct-libcurl backend; it does not automatically fall back to the browser. To prepare the browser helper, install Node.js and npm, then install the dependencies declared in `package.json` and Playwright's Chromium browser:

```bash
npm install
npx playwright install chromium
```

Run these commands from the Sonny project root after cloning in Step 2. `npm install` uses `package-lock.json`; `npm ci` can be used for an installation that strictly follows the lockfile.

#### Fedora

```bash
sudo dnf install \
    clang \
    clang-tools-extra \
    gcc-c++ \
    cmake \
    ninja-build \
    nodejs \
    npm \
    git \
    curl \
    libcurl-devel \
    json-devel \
    libsecret-devel \
    libsecret-tools \
    openssl-devel \
    pkgconf-pkg-config \
    libomp-devel \
    openblas-devel \
    libsecret \
    gdb
```

#### Ubuntu / WSL Ubuntu

```bash
sudo apt update

sudo apt install \
    build-essential \
    clang \
    clangd \
    cmake \
    ninja-build \
    nodejs \
    npm \
    git \
    curl \
    libcurl4-openssl-dev \
    nlohmann-json3-dev \
    libomp-dev \
    libopenblas-dev \
    libsecret-tools \
    libsecret-1-dev \
    libssl-dev \
    pkg-config \
    gdb
```

Verify the main tools:

```bash
clang++ --version
cmake --version
ninja --version
git --version
```

CMake **3.23 or newer** is required by Sonny's top-level configuration.

Sonny uses **C++26**, so the installed Clang version must support `-std=c++26`. Its C++ standard library must also supply `std::format` and C++20 chrono time-zone support, with system time-zone data available. Distribution defaults may be too old; the inspected local build uses Clang 23.1.5. The package commands are Linux setup examples, not fresh-install verification for every distribution release.

**WSL:** Keep the project inside the Linux filesystem (for example `~/Sonny`) rather than `/mnt/c/...`.

---

### 2. Clone Sonny

```bash
cd ~
git clone https://github.com/Evan-Montano/Sonny.git Sonny
cd ~/Sonny
```

The examples below assume the project is located at:

```text
~/Sonny/
```

---

### 3. Clone FAISS

FAISS is built from a nested checkout inside Sonny. The inspected repository records `faiss` as a Git link but supplies no `.gitmodules` file; the following command populates it when no checkout is present. If the directory already contains a checkout, use it rather than cloning over it.

```bash
cd ~/Sonny

git clone --depth 1 https://github.com/facebookresearch/faiss.git faiss
```

The resulting layout is:

```text
~/Sonny/
├── CMakeLists.txt
├── src/
├── faiss/
└── build/
```

---

### 4. Build and Install FAISS

FAISS must be built before Sonny.

```bash
cd ~/Sonny/faiss

cmake -S . -B build \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="$HOME/.local/faiss" \
    -DFAISS_ENABLE_GPU=OFF \
    -DFAISS_ENABLE_PYTHON=OFF \
    -DBUILD_TESTING=OFF

cmake --build build --target faiss
cmake --install build
```

FAISS will be installed to:

```text
~/.local/faiss
```

---

### 5. Clone, Build, and Install Google Protocol Buffers

Sonny uses Google's Protocol Buffers (Protobuf) library to deserialize binary messages received through the Webull MQTT quote stream.

Protobuf consists of two important components:

- **libprotobuf:** The C++ runtime library used to deserialize messages.
- **protoc:** The Protocol Buffers compiler, which generates C++ source and header files from `.proto` definitions.

Both must be installed.

Use the same Protobuf source revision, compiler, and runtime across development environments. The clone command below follows upstream HEAD and is **not pinned**; the installed `protoc` and linked runtime must come from the same build. The inspected local checkout is `c0d0827c8d52ab52afdf4ee477b58e78b4c903ef` and reports `38.0-dev`, rather than the README's previously stated 36.2.

Unlike FAISS, Protobuf's source, build artifacts, and installation are all kept together in the Sonny directory.

#### Clone Protobuf

```bash
cd ~/Sonny

git clone --depth 1 https://github.com/protocolbuffers/protobuf.git protobuf
```

#### Configure Protobuf

```bash
cmake -S ~/Sonny/protobuf \
    -B ~/Sonny/protobuf/build \
    -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="$HOME/Sonny/protobuf/install" \
    -DCMAKE_C_COMPILER=clang \
    -DCMAKE_CXX_COMPILER=clang++ \
    -DCMAKE_CXX_STANDARD=17 \
    -Dprotobuf_BUILD_TESTS=OFF \
    -Dprotobuf_BUILD_SHARED_LIBS=OFF
```

A few notes:

- Protobuf requires C++17 or newer. It can be built with C++17 independently of Sonny's C++26 standard.
- Tests are disabled to avoid building Protobuf's test suite.
- Static libraries are used for consistency with Sonny's other statically built dependencies.
- CMake automatically fetches Abseil if it is not already installed.

#### Build and Install

```bash
cmake --build ~/Sonny/protobuf/build --parallel 4

cmake --install ~/Sonny/protobuf/build
```

Protobuf will be installed to:

```text
~/Sonny/protobuf/install
```

#### Verify Installation

Check the Protobuf compiler:

```bash
~/Sonny/protobuf/install/bin/protoc --version
```

The version should match the source you built. On the inspected November 19 checkout:

```text
libprotoc 38.0-dev
```

Verify that the headers and libraries were installed:

```bash
test -f ~/Sonny/protobuf/install/include/google/protobuf/message.h \
    && echo "Protobuf headers installed"

find ~/Sonny/protobuf/install -name 'libprotobuf*'
```

---

### 6. Build Sonny

Return to the Sonny root directory:

```bash
cd ~/Sonny
```

Configure Sonny:

```bash
cmake -S . -B build -G Ninja \
    -DCMAKE_C_COMPILER=clang \
    -DCMAKE_CXX_COMPILER=clang++ \
    -DCMAKE_PREFIX_PATH="$HOME/.local/faiss;$HOME/Sonny/protobuf/install"
```

Build:

```bash
cmake --build build
```

FTXUI v7.0.3, GoogleTest v1.18.0, and Paho MQTT C++ v1.6.0 (including its C dependency) are fetched by CMake through `FetchContent`. Initial configuration requires network access. FAISS and Protobuf are found through the installation prefixes above; Protobuf's own dependency acquisition also requires network access when uncached.

---

### 7. Run Sonny

Launch from the project root so relative `storage/` paths resolve correctly:

```bash
./build/sonny
```

---

### 8. Normal Development

After the initial setup, FAISS and Protobuf do not need to be rebuilt every time Sonny changes.

```bash
cd ~/Sonny
cmake --build build
./build/sonny
```

---

### 9. Clean Rebuild

If CMake or the build configuration becomes corrupted, remove the build directories:

```bash
cd ~/Sonny

rm -rf build
rm -rf faiss/build
```

For a complete Protobuf rebuild, also remove its build and installation directories:

```bash
rm -rf protobuf/build
rm -rf protobuf/install
```

Then repeat **Step 4**, **Step 5**, and **Step 6**.

---

### Directory Reference

| Directory | Purpose |
|---|---|
| `~/Sonny` | Sonny source |
| `~/Sonny/faiss` | FAISS source |
| `~/Sonny/build` | Sonny build |
| `~/Sonny/faiss/build` | FAISS build |
| `~/Sonny/protobuf` | Protobuf source |
| `~/Sonny/protobuf/build` | Protobuf build |
| `~/Sonny/protobuf/install` | Installed Protobuf |
| `~/.local/faiss` | Installed FAISS |

### CMake Configuration

Sonny currently uses:

- **C++26**
- **Clang / Clang++**
- **Ninja**
- **FTXUI 7.0.3**
- **FAISS**
- **Google Protocol Buffers** (matched compiler/runtime; inspected local version 38.0-dev)
- **libcurl**
- **nlohmann/json**
- **OpenMP**
- **Paho MQTT C++ / C** (fetched and built statically with TLS by CMake)
- **libsecret** (read-only Secret Service access)

Linux builds are configured as **Debug** builds with debugging symbols and optimizations disabled, for now while development is still in progress.

The top-level CMake file currently forces `Debug` and `-g -O0`; passing `-DCMAKE_BUILD_TYPE=Release` does not override that assignment. FAISS is built separately with the Release command above. Dependency clone commands follow upstream HEAD; retain source revisions for repeatable builds. No clean dependency rebuild was performed for this documentation review.

## Configuration and Usage

Run `./build/sonny` from the project root. Edit [index_settings.json](index_settings.json) between menu operations. **Update Indexes**, **Live Runtime**, and **Offline Runtime** each read and validate one snapshot. An experiment already in progress keeps its original settings.

1. Copy an entry in `indexes`, give it a unique name, and edit its fields. Set `mode` to `single` to run the first entry, or `multi` to run all entries on the same stream. Entries may have identical window durations. The supplied single-mode control uses 60 seconds, one-second buckets, one nearby segment, and a 15-second exponential half-life. Four additional definitions preserve the other original resolutions.
2. Choose **Setup → Update Indexes** for the initial build and whenever a required representation is missing. This removes the previous contents of `storage/indexes` and `storage/metadata` and builds every distinct active representation. Each session segment contains a magnitude and a direction index. A collection becomes available when its completion manifest has been published. Repeat Update Indexes after an interruption.
3. Choose **Sandbox → Offline Runtime** to replay the configured dates, or **Sandbox → Live Runtime (Webull sandbox)** to consume Webull quotes. The live provider requires sandbox credentials in Linux Secret Service. Use the up and down arrows to inspect each active index, including its loaded segments (numbered from zero at the open), hits across scored horizons and caps, and latest search/forecast time. Escape ends the run and scores available outcomes.

| Top-level field | Meaning |
|---|---|
| `mode`, `indexes` | Execution mode and ordered, nonempty array of definitions. Every entry is validated, including inactive ones. |
| `training_from`, `training_before` | Inclusive first date and exclusive cutoff for training records, in YYYY-MM-DD format. |
| `dates` | Distinct replay weekdays on or after the cutoff, processed in chronological order. Offline requires at least one local record file. |
| `prediction_interval_seconds` | Positive market-time cadence. An anchor is eligible when its Unix second is divisible by this value. |
| `max_carried_forward_seconds` | Maximum live gap filled with unobserved seconds before a continuity reset. Zero resets on any gap. |
| `flat_move_epsilon` | Positive midpoint-change threshold for flat direction votes and evaluation. |

| Per-index field | Meaning |
|---|---|
| `name` | Unique display and log identifier. |
| `window_seconds`, `resolution_seconds` | Uniform form: positive input duration and bucket width. The width must divide the duration. Each bucket stores net displacement. |
| `window_segments` | Mixed-resolution form, used instead of the two fields above (using both is rejected): an ordered, nonempty array of `{"duration_seconds": d, "resolution_seconds": r}`, oldest segment first. Each `r` must divide its `d`; the total must fit in a session together with the longest horizon. Errors name the index and field, e.g. `indexes[12] "Mixed 300s": window_segments[1].resolution_seconds must divide window_segments[1].duration_seconds`. |
| `half_hour_segments` | Number of adjacent half-hours searched, from 1 to 13, limited to segments with eligible historical anchors. |
| `horizons` | Distinct positive forecast offsets in elapsed seconds. Input plus longest horizon must fit in a regular session. Outcomes always use one-second deltas. |
| `match_caps`, `query_results` | Distinct positive caps on usable matches. Optional candidate count defaults to the largest cap and must cover it. |
| `magnitude_distance_epsilon`, `magnitude_distance_power` | Positive parameters for the magnitude match vote, `1 / (squared_distance + epsilon)^power`. Direction matches use `1 / (1 + squared_distance)`. |
| `temporal_weighting` | Use `{"type":"none"}` for unweighted signs, or `{"type":"exponential","half_life_seconds":15,"average_weight":1.3}`. Exponential weights use elapsed age in seconds and normalize to the requested average (default 1). Stored and query direction coordinates both use the square root of each weight for FAISS squared L2. |

**Mixed-resolution example.**

```json
{
  "name": "Mixed 300s",
  "window_segments": [
    {"duration_seconds": 240, "resolution_seconds": 12},
    {"duration_seconds": 40,  "resolution_seconds": 2},
    {"duration_seconds": 20,  "resolution_seconds": 1}
  ],
  "half_hour_segments": 5,
  "horizons": [1, 2, 4, 8, 15, 30, 60, 120, 180],
  "match_caps": [2, 4, 8, 16, 32, 64, 128],
  "query_results": 128,
  "magnitude_distance_epsilon": 0.000001,
  "magnitude_distance_power": 2,
  "temporal_weighting": {"type": "exponential", "half_life_seconds": 75, "average_weight": 1.3}
}
```

Uniform and mixed definitions can be active together in `multi` mode. They share one rolling history sized to the longest active window, and each definition queries its own suffix of it.

**When to rebuild.** The index identity includes the training cutoff and training record contents, the full ordered segment list (uniform windows are one segment), the direction transform (half-life and average weight), and the longest horizon. The shape part reads, for example, `w300-240x12_40x2_20x1-hl75-avg1.3-future180`. The longest horizon determines which historical windows have a complete future before the close. Changes to other horizons, match caps, candidate count, vote parameters, segment count, names, cadence, replay dates, or execution mode can reuse any required representations present in the completed collection. Both runtimes check the manifest and file digests before consuming observations. **After upgrading to the mixed-resolution build, run Update Indexes once.** The shape identity and the normalization/direction sidecar schemas changed (normalization schema 5 stores one statistics entry per resolution plus `window_segments`), so earlier builds fail verification with a message to rebuild rather than being loaded. A uniform rebuild produces byte-identical FAISS index files to the previous version.

**Capacity.** A full half-hour has up to 1,800 anchors per training date. Each anchor occupies two 60-float vectors and two 12-byte disk locations, or 504 bytes (generally `2 × dimension × 4 + 24`; the three supplied mixed layouts also have 60 dimensions). At the supplied cutoff, allow **1.93 GiB per configuration per full segment**, **3.85 GiB for two configurations**, or **9.64 GiB for all five** with one segment each. Multiply by `half_hour_segments`, then allow a shared **204 MiB** for the signed training records, plus library, allocator, transient metadata and log buffers. These are payload estimates. Runtime shares identical resident location tables. The final half-hour has fewer eligible anchors because inputs and futures must finish before the close. All five complete index collections require approximately **123 GiB** together, in addition to source records and runtime logs. During generation FAISS buffer growth can exceed the final size of a segment pair.

**Logs and comparisons.** Per-date JSON Lines files are under `storage/logs/{live,offline}/<run-id>/<date>.jsonl`. Each log starts with the complete settings snapshot and training dataset identity. Match events record ranked origins, squared distances and RMS distances per dimension. Forecast events include magnitudes, signed predictions, agreement and effective counts. Evaluation events contain actual outcomes, observed seconds, absolute errors, zero-movement baselines and directional classifications. A null actual marks an incomplete horizon. Numeric zero distinguishes a stationary actual or zero forecast in its respective field. Performance events report milliseconds per configuration and anchor. The configuration event lists `active_indexes` (name, shape identity, input seconds, `window_segments`, dimension), and every index event carries `window_segments`. `bucket_seconds` holds the uniform resolution and is `null` for mixed windows; `segments` is still the number of half-hours searched. Compare complete outcomes by intersecting date, anchor, horizon and cap across the selected resolutions. Shorter windows retain their earlier forecasts.

From **Setup**, choose **Download Missing Records (Keeps Existing)** to acquire absent or invalid days, then **Update Indexes** for the active configuration. Download/rebuild operations can take substantial time. **Run All Setup Processes (Clears Everything)** deletes corpus, record, and index directories before rebuilding; **Download Historical Records (Clears Existing)** replaces daily exports. **Clear Log File** truncates the current day's evidence after a UI confirmation. Keep experiment logs before using it.

Failed daily exports are saved as record filenames in `storage/records/failed_downloads.json`, including failures from temporary network or file errors. **Download Missing Records (Keeps Existing)** skips these entries on later runs. **Download Historical Records (Clears Existing)** retries them and removes entries that succeed. To retry an individual day in missing-only mode, remove its filename from the JSON list; deleting the tracking file retries all failed days. Failures are saved immediately, so completed failure tracking survives an interrupted run.

The general application log remains under `storage/logs/<local-date>.log`. **Clear Log File** applies to that application log. Experiment logs are separate date-specific files.

The helper scripts provide the same workflow: `./build.sh` configures/builds Sonny using existing dependencies; `bash tests.sh` runs CTest; `./full-build.sh` deletes dependency/application build directories, rebuilds, installs, and tests. The full script expects FAISS and Protobuf source directories to exist.

## Testing

```bash
cmake --build build --target sonny_common_tests
ctest --test-dir build --output-on-failure
# Or, after building:
./tests.sh
```

GoogleTest cases cover date/time and JSON helpers, window layouts (bucket boundaries, midpoint ages, contiguity, identities), vector construction (historical/query equivalence, bit-for-bit equivalence of uniform vectors with the previous implementation, per-resolution normalization, temporal weights), mixed-window settings validation, exact mixed distance rescaling, live/offline equivalence with uniform and mixed indexes together, index persistence and ranking, segment selection, Webull signing/schema behavior, aggregation, rolling snapshots, historical lookup, and forecast construction. Tests use small fixtures and temporary storage; they do not establish external service reliability, forecast quality, or runtime throughput. `npm test` is a placeholder, not the C++ test runner.

## Engineering Highlights

- Designed an end-to-end C++ system spanning historical acquisition, binary storage, similarity search, streaming ingestion, and experimental evaluation.
- Implemented four-byte one-second records for a measured 53.16-million-record historical dataset, with daily validation and recoverable file replacement.
- Integrated FAISS exact search into 13 time partitions and separate magnitude/direction representations, managing a 7.92 GiB index collection through selective loading.
- Separated quote processing from forecast computation using mutex-protected rolling snapshots, stateless evaluation of the captured held-out future, and managed stream shutdown.
- Integrated signed HTTPS, TLS MQTT, Protobuf decoding, Secret Service credentials, and a terminal UI; compared independently labeled forecast configurations against subsequent sandbox observations.

## Current Limitations and Future Development

Financial predictive usefulness remains unestablished. Production out-of-sample validation, stronger baselines, longer retained experiments, and forecast availability timing remain necessary. Exact flat search duplicates overlapping vectors and trades search coverage against memory; there is no compressed index or disk-backed search. Runtime RSS, query latency distributions, quote rates, construction times, and isolated evaluation throughput remain unmeasured.

Mixed-resolution windows: FAISS preselection within each half-hour uses that half-hour's unscaled distances, so for mixed windows the candidate set can differ slightly from a common-scale search (see above). A layout written as several segments with the same resolution (for example `240x5_60x5`) builds the same vectors as `300x5` but has a different identity and is built separately. Direction weighting deliberately gives finer, recent segments more influence than their share of time.

Historical sessions use a fixed regular-session length without a holiday/early-close calendar. The live clock rejects premarket/weekends but clamps after-hours timestamps to the final session second rather than rejecting them. The record format has no portable schema header, and experiment/index provenance is incomplete.
