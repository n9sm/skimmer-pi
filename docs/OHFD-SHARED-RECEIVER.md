# OHFD side-channel (shared SDRplay receiver)

Skimmer Pi can optionally feed `ohfd-decode` from the same SoapySDR CF32 stream
used by the CW/RTTY decoder. It does **not** open a second SDR device and does
not change the CW/RTTY pipeline.

## Requirements

- A working `ohfd-decode` executable available in `PATH`, or specify it with
  `--ohfd-binary /absolute/path/to/ohfd-decode`.
- The receiver IQ sample rate must be one of the existing Skimmer Pi rates:
  192, 384 or 768 kS/s.
- The OHFD USB dial frequency must be inside the instantaneous IQ passband.
- Supply the receiver Maidenhead locator with `--ohfd-grid` if you want the
  decoder to include it in reports. Use `--ohfd-log FILE` to retain decoded
  JSONL records locally; without it, decoder stdout is discarded.

## Enable OHFD

For a fixed 20 m OHFD dial, with the SDR centred on that same dial:

```sh
./build/skimmer-soapy \
  --device "driver=sdrplay" \
  --freq 14085000 --rate 192000 \
  --mode cw --call IZ3NVR \
  --ohfd --ohfd-grid JN65EP --ohfd-log /home/pi/ohfd.jsonl
```

OHFD's signal sub-band is centred 2600 Hz above the USB dial. The bridge
mixes that channel to baseband, filters it and decimates it to 800 Hz complex
IQ before writing it to `ohfd-decode --rate 800 --format cf32` through stdin.

If the SDR centre frequency is different from the OHFD USB dial, specify the
dial separately. For example, the SDR can remain centred at 14.050 MHz while
OHFD listens on the 14.085 MHz USB dial, provided that channel remains inside
the receiver's instantaneous bandwidth:

```sh
--freq 14050000 --rate 192000 --ohfd --ohfd-dial 14085000
```

The `--ohfd-dial` value is the USB dial frequency, not the RF centre of the
OHFD sub-band. The bridge adds the documented +2600 Hz offset internally.

## Directory reporting

Public OHFD directory reporting is deliberately opt-in:

```sh
--ohfd --ohfd-grid JN65EP --ohfd-directory
```

Without `--ohfd-directory`, the decoder does not send directory heartbeats
or spots. The receiver callsign comes from the existing `--call` option.

## PSKReporter

PSKReporter forwarding is a separate opt-in and uses the IPFIX/UDP client
built into current `ohfd-decode` releases. Enable it with:

```sh
--ohfd --call IZ3NVR --ohfd-grid JN65EP --ohfd-pskreporter
```

The bridge passes `--dial`, `--rx-call`, and `--rx-grid` to the decoder; the
reported RF frequency therefore follows the configured OHFD dial (including
hops when `--ohfd-dial` is omitted). The decoder sends OHFD spots with their
`OHFD30`, `OHFD60`, or `OHFD120` mode to `report.pskreporter.info:4739`.
This requires an `ohfd-decode` build whose CLI supports `--pskreporter`;
older binaries will reject the option at startup. PSKReporter and OHFD
Directory reporting can be enabled independently or together. Both are off
unless their respective flags are supplied.

## Hopping and coexistence

- CW/RTTY remains the original Skimmer Pi decoder and keeps its existing
  mode, confidence, Telnet and dashboard behaviour.
- OHFD runs in a separate worker with a bounded queue. It cannot block the
  Soapy acquisition thread or the CW/RTTY pipeline. If its queue overflows,
  OHFD is restarted after the discontinuity rather than being fed a silently
  corrupted IQ stream.
- On a retune, the OHFD frontend and decoder are restarted so samples from
  different RF centres are never mixed in one OHFD decode window.
- If `--ohfd-dial` is omitted, the OHFD USB dial follows the current SDR
  centre frequency (including hops). If it is supplied, OHFD stays on that
  fixed dial and the bridge tracks its offset from the SDR centre.
- A single receiver still has only one instantaneous bandwidth. CW/RTTY and
  OHFD can operate together only while the OHFD sub-band is inside that
  bandwidth. Hopping between distant bands cannot monitor all of them at
  once. OHFD beacon reception also needs long uninterrupted listening windows;
  short CW hop dwells will reduce the chance of decoding longer OHFD tiers.

The bridge is optional and disabled by default. Existing invocations without
`--ohfd` retain the original receiver path.
