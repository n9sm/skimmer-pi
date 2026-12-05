# Changelog

## Unreleased — downstream SoapySDR/dashboard edition

- Add a direct headless SoapySDR receiver using the shared CW/RTTY pipeline.
- Add configurable frequency hopping and runtime dashboard controls for
  hopping and minimum spot-publication confidence.
- Add a local browser dashboard with per-band activity colours, decode trend,
  heatmap and system monitoring.
- Add persistent station history, CSV/ADIF exports and an explicit
  clear-history action.
- Add solar/geomagnetic indicators and dropped-IQ-block monitoring.
- Refresh documentation and build/test workflow for downstream publication.

The original GTK/TCI application and decoding engine are inherited from
[OK1BR/skimmer-for-linux](https://github.com/OK1BR/skimmer-for-linux).
