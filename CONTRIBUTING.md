# Contributing

Bug reports, reproducible decode examples, documentation fixes and focused
code improvements are welcome.

Before a substantial change, open an issue describing the problem and the
intended approach. This is especially important for changes to channelization,
CW/RTTY decoding, callsign validation or spot policy: a change can appear to
improve one signal while reducing precision elsewhere.

## Pull requests

- Keep changes focused and explain the motivation.
- Preserve the upstream copyright notices and all vendored license files.
- Do not commit receiver logs, callsign histories, IQ recordings, credentials
  or machine-specific configuration.
- Include or update offline tests for changes to the engine.
- For DSP/decoder changes, describe the test corpus and before/after results;
  where possible include reproducible off-air IQ fixtures that may legally be
  redistributed.
- State clearly whether the change has been tested with a real SDR, and list
  the receiver, driver and sample rate used.

A successful compile is necessary but does not replace a live receiver test.
