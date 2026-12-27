# Skimmer Pi — SoapySDR headless edition
[![License: GPL-3.0](https://img.shields.io/badge/License-GPL--3.0-blue.svg)](LICENSE)
[![CI](https://github.com/n9sm/skimmer-pi/actions/workflows/build.yml/badge.svg)](https://github.com/n9sm/skimmer-pi/actions)   


<p align="center">
<img width="290" height="197" alt="Badge Skimmer Pi_ Radio SDR Neon" src="https://github.com/user-attachments/assets/5362a1d1-d35d-4159-92ed-649e492e5ca8" />
</p>


<p align="center">
<img width="280" height="187" alt="Badge Skimmer Pi_ Radio SDR Neon" src="https://github.com/user-attachments/assets/e957ee99-911f-437f-b33d-0d2b0583b684" />
</p>

A Linux CW/RTTY (and OHFD) skimmer with a **direct SoapySDR receiver**, a local Telnet
spot feed and a browser dashboard. It can run unattended on a Raspberry Pi
without a desktop session.

This repository is a downstream adaptation of
[OK1BR/skimmer-for-linux](https://github.com/OK1BR/skimmer-for-linux). It
retains the original GTK4/TCI application and shared C decoding engine, and
adds a headless SoapySDR input path with receiver monitoring and controls.
The original project and its author remain credited; see
[Upstream and licensing](#upstream-and-licensing).

> **Project status:** field-tested. The headless receiver has
> been used with a Raspberry Pi 4 and an SDRplay RSP1 through SoapySDR. Other
> radios and Linux distributions may work, but are not yet claimed as tested.

## Features

- **Direct SDR input:** acquires complex-float IQ from a SoapySDR-compatible
  receiver without requiring a TCI server or desktop application.
- **CW and RTTY decoding:** uses the existing shared decoding pipeline. The
  selected mode is fixed for each process run.
- **Automatic band hopping:** loads a user-editable frequency/dwell plan and
  can be enabled or disabled from the dashboard or terminal.
- **Local Telnet feed:** publishes qualified spots in a CW-Skimmer-compatible
  format for a logger or cluster client on the local network. It does not
  upload spots to the Reverse Beacon Network.
- **Web dashboard:** live station table, per-band colours and activity,
  decode trend, band/hour heatmap, receiver controls and system monitoring.
- **Persistent history:** station observations are stored across restarts;
  CSV and ADIF exports are available. ADIF entries represent heard stations,
  not confirmed QSOs.
- **System diagnostics:** CPU, memory, temperature, disk usage, system and
  process uptime, IQ overflow and dropped-IQ-block counters.
- **OHFD receive-side decoding:** optional `ohfd-decode` integration using the same SDR IQ stream as CW/RTTY, with independent opt-in reporting to the OHFD directory (`ohfd.org`) and PSKReporter.
- **Propagation panel:** solar flux, sunspots, A-index, K-index and X-ray
  information from an external feed (Internet access required).

The confidence control is a **spot-publication threshold**. It does not
change decoder DSP or suppress decoded stations from the dashboard's live
station table. Band hopping requires a hop file; the dashboard cannot invent
or edit the frequency plan.

## Repository layout

```text
src/
  app/                 Original GTK4/TCI desktop application
  engine/              Shared CW/RTTY decoding and spot pipeline (C)
  soapy_main.cpp       Headless SoapySDR executable and embedded HTTP dashboard
vendor/                Vendored DSP/support components and their notices
examples/               Example CW and RTTY hop plans
docs/                   Headless, dashboard, architecture and inherited docs
tools/                  Diagnostic analysis utilities
data/                   Desktop integration assets for the original GTK app
.github/workflows/      Build and offline-test CI
```

The headless HTTP server, dashboard markup and its handlers are currently
implemented in `src/soapy_main.cpp`. This is a known maintainability item;
the file has deliberately not been split during this publication-preparation
pass to avoid changing the working receiver path.

## Hardware and software requirements

### Headless SoapySDR receiver

- Linux, preferably a 64-bit system (works on Raspberry Pi 4).
- A SoapySDR-compatible SDR and its driver/plugin.
- For an SDRplay RSP1: SDRplay API and the SoapySDRPlay support module must
  be installed separately from this repository.
- A C/C++ toolchain, Meson, Ninja and the development libraries listed below.

### Build dependencies (Debian 13 / Raspberry Pi OS)

```bash
sudo apt update
sudo apt install -y \
  build-essential meson ninja-build pkg-config desktop-file-utils \
  libgtk-4-dev libadwaita-1-dev libglib2.0-dev \
  libwebsockets-dev libfftw3-dev libcurl4-openssl-dev \
  libsoapysdr-dev
```

The SoapySDR executable is added by Meson only when the SoapySDR development
package is found. If `skimmer-soapy` is not produced, check the Meson
configuration output for the SoapySDR dependency.

## Build

From the repository root:

```bash
meson setup build --buildtype=release
meson compile -C build -j 4
meson test -C build --print-errorlogs
```

Check that the headless executable exists:

```bash
test -x build/skimmer-soapy && echo "skimmer-soapy built successfully"
```

The original GTK desktop application is also built by the project. Its
inherited documentation is available in
[`docs/UPSTREAM-GTK-README.md`](docs/UPSTREAM-GTK-README.md).

## Run the headless skimmer

Example for CW on an SDRplay RSP1, using the included European CW hop plan:

```bash
./build/skimmer-soapy \
  --device "driver=sdrplay" \
  --freq 14050000 \
  --rate 192000 \
  --mode cw \
  --call N0CALL \
  --port 7300 \
  --http-port 8080 \
  --min-confidence 0.85 \
  --hop-file examples/hops-cw-eu.txt
```

Replace `N0CALL` with your own callsign. To start on one fixed frequency,
omit `--hop-file`. For RTTY, use `--mode rtty` and the RTTY hop plan:

```bash
./build/skimmer-soapy \
  --device "driver=sdrplay" \
  --freq 14080000 \
  --rate 192000 \
  --mode rtty \
  --call N0CALL \
  --port 7300 \
  --http-port 8080 \
  --hop-file examples/hops-rtty-eu.txt
```

See [`docs/HEADLESS-SOAPYSDR.md`](docs/HEADLESS-SOAPYSDR.md) for all command
line options, hop-plan format, logging and operational details.

### Optional OHFD decoder and spot reporting

OHFD support is an optional side-channel. Skimmer Pi forwards a filtered
800 Hz CF32 stream from the **same SoapySDR receiver** to an external
`ohfd-decode` executable. It does not open a second SDR, replace the CW/RTTY
decoder, or alter the CW/RTTY band-hop plan.

Install/build a compatible `ohfd-decode` separately and make it available in
`PATH`, or provide its absolute path with `--ohfd-binary`. The current
integration expects an `ohfd-decode` build that supports the options used by
the bridge; in particular, PSKReporter forwarding requires support for
`--pskreporter`.

Example enabling OHFD decoding and both online reporting destinations:

```bash
./build/skimmer-soapy \
  --device "driver=sdrplay" \
  --freq 14085000 \
  --rate 192000 \
  --mode cw \
  --call N0CALL \
  --port 7300 \
  --http-port 8080 \
  --min-confidence 0.85 \
  --hop-file examples/hops-cw-eu.txt \
  --ohfd \
  --ohfd-grid JN00XX \
  --ohfd-directory \
  --ohfd-pskreporter
```

Replace the callsign and Maidenhead locator with your own station details.
The two reporting destinations are independent and **opt-in**:

- `--ohfd-directory` enables reporting to the public OHFD directory at
  [ohfd.org](https://ohfd.org).
- `--ohfd-pskreporter` enables OHFD spot forwarding to PSKReporter using
  IPFIX/UDP (`report.pskreporter.info:4739`). The decoder reports the OHFD
  tier as `OHFD30`, `OHFD60` or `OHFD120`.

You can enable either destination alone, both together, or neither. Merely
specifying `--ohfd` enables decoding; it does not publish spots online.
PSKReporter requires a valid station callsign (`--call`), a receiver locator
(`--ohfd-grid`) and a compatible `ohfd-decode` binary. Older decoder builds
that do not recognize `--pskreporter` will fail to start with that option.

The OHFD USB dial defaults to the current SDR centre frequency. Use
`--ohfd-dial HZ` to select a separate fixed USB dial; the OHFD signal
sub-band is internally offset by +2600 Hz. The selected OHFD channel must
remain inside the instantaneous SDR bandwidth. On retunes, the OHFD decoder
is restarted so samples from different RF centres are not combined. A single
receiver cannot monitor distant bands simultaneously, and short CW hop dwells
may be insufficient for longer OHFD beacon tiers.

See [`docs/OHFD-SHARED-RECEIVER.md`](docs/OHFD-SHARED-RECEIVER.md) for
frequency planning, decoder requirements, logging and coexistence details.

## Dashboard and data

<img width="972" height="835" alt="image" src="https://github.com/user-attachments/assets/c0f8c6b0-9b3d-4c1f-a4ae-8164e21722ac" />

By default, the dashboard listens on TCP port `8080`; the local Telnet feed
uses port `7300`. Open `http://<raspberry-pi-address>:8080/` from a browser on
the same trusted LAN.

History is stored under:

```text
~/.local/share/skimmer-for-linux/history.csv
```
Heatmaps .jpg files are saved at 00.00UTC each day and stored in:

```text
~/.local/share/skimmer-for-linux/heatmap-archive/
```

The dashboard provides CSV and ADIF downloads. The history-clear action
truncates the persistent history file; it cannot be undone. Export important
data before clearing it.

The dashboard's solar/geomagnetic panel needs Internet access. If the external
feed is unavailable, the values are shown as unavailable; decoding does not
depend on this service.

## Network and security warning

**The current dashboard has no authentication and binds to all network
interfaces (`0.0.0.0`).** It exposes receiver information and state-changing
controls, including deletion of persistent history. Use it only on a trusted
private LAN. Do not port-forward it, expose it directly to the Internet, or
place it on an untrusted network. Restrict access with your network firewall
or VPN. Authentication and configurable bind-address support are future work.

The Telnet feed is intended for local logging software. The receiver path is
receive-only; this program does not key the radio.

## Performance notes

The IQ acquisition thread seldomly feeds a bounded processing queue. Messages such as
`engine behind` or `IQ block dropped` mean that the processing pipeline did
not keep up with incoming IQ for that interval. A small isolated count may
not invalidate an entire session, but repeated growth deserves investigation.
The dashboard exposes the dropped-block counter to help correlate it with
CPU load, temperature and receiver activity. Do not assume that a long run is
loss-free solely because the process remains running.

## Upstream and licensing

This work is derived from
[OK1BR/skimmer-for-linux](https://github.com/OK1BR/skimmer-for-linux),
created by Richard Fakenberg (OK1BR). The upstream GTK application, shared
engine and vendored components retain their respective notices and licenses.

The project is distributed under **GNU GPL-3.0-or-later**; see
[`LICENSE`](LICENSE) and the vendor-specific notices in the `vendor/`
directories. Keep the upstream attribution and license notices when copying,
modifying or redistributing the code. This repository does not claim authorship
of the original skimmer engine.

## Documentation

- [Headless SoapySDR operation](docs/HEADLESS-SOAPYSDR.md)
- [OHFD shared-receiver operation](docs/OHFD-SHARED-RECEIVER.md)
- [Dashboard, history and exports](docs/SOAPY-DASHBOARD.md)
- [Architecture and known limitations](docs/ARCHITECTURE.md)
- [Upstream GTK desktop application documentation](docs/UPSTREAM-GTK-README.md)
- [Contributing](CONTRIBUTING.md)
- [Changelog](CHANGELOG.md)



