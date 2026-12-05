# Architecture and known limitations

## Components

- `src/engine/` contains the shared C pipeline: IQ processing, channelization,
  CW/RTTY decoding, callsign extraction/validation, station tracking and spot
  output.
- `src/app/` contains the inherited GTK4/libadwaita desktop application and
  its TCI integration.
- `src/soapy_main.cpp` is the headless SoapySDR host. It opens the SDR, feeds
  IQ into the shared pipeline, runs the local Telnet feed and hosts the HTTP
  dashboard, history/export handlers, system monitor and solar-data worker.
- `vendor/` contains vendored dependencies or API headers. Preserve each
  component's own license and provenance notices.
- `examples/` contains sample CW and RTTY hop plans.
- `tools/` contains post-run diagnostic utilities.

## Deliberate scope of this publication pass

The receiver/decoder pipeline was not refactored for repository publication.
The dashboard and its HTTP handlers remain embedded in
`src/soapy_main.cpp`. Splitting that translation unit into a dashboard server,
HTTP handlers, history/export code and solar-data module would improve
maintainability, but it should be done as a separate change with a successful
build and live receiver regression test.

The `skimmer-soapy` executable is conditional in `meson.build`: it is built
only when a C++ compiler and the SoapySDR development package are available.
The SDRplay API and SoapySDRPlay runtime module are external system
installations and are not shipped in this repository.

## Known limitations before a stable release

1. The dashboard has no authentication and binds to all interfaces. It must
   remain on a trusted LAN; do not expose it to the Internet.
2. The dashboard is implemented in one large C++ translation unit and should
   eventually be split into maintainable modules.
3. The included hop plans are examples, not a complete regulatory band plan.
4. Solar/geomagnetic data depends on an external HTTP feed and may be absent
   when Internet access or the provider is unavailable.
5. A successful build does not prove real-time performance on every SDR/CPU.
   Validate dropped-IQ-block behaviour during long-running sessions.
6. The inherited upstream desktop packaging metadata was intentionally not
   carried into this downstream repository's active release pipeline. A
   release/package workflow must be configured for this repository and must
   include the SoapySDR runtime dependencies before publishing binaries.
