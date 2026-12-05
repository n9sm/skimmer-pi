# SoapySDR dashboard, history and exports

The headless `skimmer-soapy` process serves a browser dashboard on
`http://<receiver-address>:8080/` by default. The port can be changed with
`--http-port`, or the HTTP server can be disabled with `--no-http`.

## Dashboard sections

- **Live signals:** currently tracked stations, with callsign/mode filtering
  and band-coloured labels.
- **Band activity:** current tracked-station counts by amateur band.
- **Decode trend:** decoder text callback events over a rolling 24-hour view,
  with separate coloured series for each band. It is an event count, not a
  count of unique callsigns or confirmed spots.
- **Band/hour heatmap:** activity grouped by band and UTC hour.
- **Receiver controls:** enable/disable an already configured hop plan and
  adjust the minimum confidence used for spot publication.
- **Persistent history:** deduplicated on-screen view, with full CSV and ADIF
  exports and a destructive clear-history action.
- **System monitor:** CPU, RAM, temperature, filesystem capacity/use/free
  space, system uptime, skimmer process uptime and dropped-IQ-block count.
- **Solar and geomagnetic conditions:** SFI, sunspots, A-index, K-index and
  X-ray class from an external HamQSL feed. Internet access is required; the
  feed is informational and does not affect decoding.

## Receiver controls

Band hopping is available only if the process was started with `--hop-file`.
The dashboard can turn the loaded plan on or off, but cannot edit its
frequencies or dwell times. The process must be restarted to load a different
plan.

The confidence slider changes the existing pipeline confidence threshold at
runtime. It controls spot publication only; it does not change decoder DSP,
reception or the live station table. A value of 0% disables this confidence
gate, but other callsign and spot-policy checks remain active.

## Persistent history

The station history is stored at:

```text
$XDG_DATA_HOME/skimmer-for-linux/history.csv
```

If `XDG_DATA_HOME` is not set, the usual path is:

```text
~/.local/share/skimmer-for-linux/history.csv
```

The history is appended as station reports are updated and survives process
restarts. The in-memory view is bounded to avoid unbounded RAM growth. The
on-screen history is deduplicated to the latest observation for each
callsign/band/mode combination; the underlying file and exports retain the
full set of stored records.

The dashboard provides:

- `/export.csv` — the complete persistent CSV history.
- `/export.adi` — ADIF observations derived from the history.
- A **Clear history** action that truncates the persistent history file.

Clearing history is irreversible. Export or copy the file first if the data
may be useful later. ADIF records are explicitly listening observations, not
confirmed QSOs; review them before importing into a confirmed-contact log.

## Network security

The current HTTP server binds to `0.0.0.0` and has no authentication. The
control endpoint can change receiver state and clear persistent history. Keep
the dashboard on a trusted private LAN, restrict it with a firewall or VPN,
and never expose it directly to the public Internet. Authentication and a
configurable bind address are not implemented yet.

## Interpreting dropped IQ blocks

The `IQ block dropped` counter records blocks that the processing pipeline
could not accept because it was behind the incoming stream. Correlate changes
with CPU load, temperature, sample rate and decoding activity. The counter is
not an RF signal-quality metric; it describes host-side processing pressure.
