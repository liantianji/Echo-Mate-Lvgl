# Embedded CA bundle

`ca-certificates.crt` is the standard Mozilla/CA-certificates bundle used by the
device build. It is embedded into the executable through `tools/embed_binary.py`
and parsed from memory by the HTTP and WebSocket TLS clients; the device no longer
reads a runtime CA path.

To refresh it, replace this file with a reviewed `ca-certificates.crt` bundle and
rebuild the host and ARM targets.
