# Security notes

The current headless HTTP dashboard is intended for a trusted private LAN
only. It binds to all network interfaces and does not implement
authentication. Its control endpoint can change hopping/confidence settings
and delete persistent history.

Do not port-forward the dashboard or expose its HTTP port to the public
Internet. Restrict access using a host firewall, network firewall or VPN.

Do not include credentials, private station logs, personal contact data or
unredacted diagnostic files in public bug reports. The project does not yet
provide a dedicated private vulnerability-reporting contact; if GitHub
Private Vulnerability Reporting is enabled for the repository, use that
channel for sensitive security reports.
