# Headless SoapySDR backend

`skimmer-soapy` is a standalone receiver process that obtains IQ directly
through SoapySDR and feeds the existing `SkimPipeline`. It shares the CW/RTTY
decoding and spot-validation engine with the original GTK/TCI application;
it does not require the GTK application or a TCI server to be running.

## Data path

```text
SoapySDR receiver -> CF32 IQ -> bounded pipeline queue -> channelizer
                   -> CW or RTTY decoders -> callsign/spot policy
                   -> local Telnet feed + dashboard/history callbacks
```

The executable is built only when Meson finds the SoapySDR development
package. For an SDRplay receiver, install the SDRplay API and the SoapySDRPlay
module separately. Those vendor components are not bundled here.

## Basic invocation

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

For a fixed-frequency session, omit `--hop-file`. Use
`examples/hops-rtty-eu.txt` with `--mode rtty`. The included hop files are
example operating windows, not a regulatory band-plan database; check local
band plans and operating practice before using or adapting them.

## Command-line options

| Option | Meaning | Default |
|---|---|---|
| `--device KWARGS` | SoapySDR device arguments | `driver=sdrplay` |
| `--freq HZ` | RF centre frequency | 14.050 MHz |
| `--rate HZ` | IQ sample rate; supported values are 192/384/768 kS/s | 192 kS/s |
| `--mode MODE` | `cw` or `rtty` | `cw` |
| `--hop-file FILE` | Frequency and optional dwell plan | disabled |
| `--dwell SEC` | Default dwell for hop entries | 60 s |
| `--respot SEC` | Re-spot interval while a station remains heard | 600 s |
| `--min-confidence N` | Mean decoder confidence required for spot publication, 0..1 | 0.85 |
| `--gain DB` | Manual overall gain; omitted means driver automatic gain where supported | automatic |
| `--call CALL` | Spotter callsign in the Telnet feed | `N0CALL` |
| `--port PORT` | Local Telnet feed port | 7300 |
| `--http-port PORT` | Dashboard HTTP port | 8080 |
| `--no-http` | Disable the dashboard | off |
| `--log FILE` | Append human-readable decoded text | disabled |
| `--diag-log FILE` | Append structured JSONL diagnostics | disabled |
| `--verbose` | Print decoded text and operational details | off |
| `--invert-iq` | Conjugate IQ if on-air testing proves spectrum orientation is mirrored | off |
| `--list` | List SoapySDR devices and exit | — |
| `--help` | Show command help | — |

`--min-confidence` is a spot-publication gate. It does not change decoder
DSP and does not remove decoded stations from the dashboard's live station
table. A value of `0` disables this confidence gate; callsign validation and
other spot policy checks still apply.

## Hop-plan format

One frequency in Hz per line, optionally followed by a dwell time in seconds.
Blank lines and lines beginning with `#` are ignored.

```text
# frequency_hz dwell_seconds
1820000 60
3560000 60
7030000 60
10120000 45
14050000 60
21050000 45
28050000 45
```

The dashboard can enable or disable hopping while the process is running. It
cannot edit the frequency plan; change the file and restart the process to
use a different plan. The selected decoder mode is fixed for the lifetime of
the process.

## Runtime console commands

When the process is attached to a terminal, the following commands are
available:

- `next` — move to the next configured hop.
- `hop on` / `hop off` — enable or disable automatic hopping.
- `freq HZ` — tune manually; manual tuning disables hopping.
- `quit` — stop the process.

Decoded text is quiet by default. `--verbose` enables continuous console
output; it is not required for normal operation.

## Logs and diagnostics

Logging is disabled by default. For example:

```bash
./build/skimmer-soapy ... \
  --log skimmer-decodes.log \
  --diag-log skimmer-diagnostics.jsonl
```

The JSONL diagnostic stream includes session, retune, source-error/overflow,
tune-epoch and finalized decode-candidate/rejection events. Each line is an
independent JSON object and can be filtered with `jq`. The helper script
[`tools/analyze-diagnostics.py`](../tools/analyze-diagnostics.py) produces a
compact summary:

```bash
python3 tools/analyze-diagnostics.py skimmer-diagnostics.jsonl
python3 tools/analyze-diagnostics.py skimmer-diagnostics.jsonl --call F5IN
```

These files can grow during long sessions. Store them on a filesystem with
sufficient free space and rotate or archive them deliberately. Runtime logs
and listening history should not be committed to Git.

## RF and hardware notes

- Close other SDR applications before starting the process if they may
  already own the receiver.
- The program is receive-only and has no PTT/CAT TX-hold input in this direct
  SoapySDR path. Mute or otherwise protect the receiver during transmissions.
- Use `--invert-iq` only after confirming mirrored spectrum orientation with
  an on-air signal.
- Repeated `IQ block dropped` / `engine behind` messages indicate that the
  processing pipeline is falling behind the incoming sample stream.

See [the dashboard guide](SOAPY-DASHBOARD.md) for the HTTP interface and
persistent data behaviour.
