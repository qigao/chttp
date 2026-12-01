"""Enforce the retained-send source boundary for the HTTP transport."""

from pathlib import Path
import re


root = Path(__file__).resolve().parents[2]
production_files = (
    "http_server/src/chttp_server.c",
    "http_client/src/chttp_client.c",
    "http_client/src/chttp_h2_session.c",
    "http_client/src/chttp_websocket_client.c",
    "http_client/src/chttp_websocket_pool.c",
)
for path in production_files:
    source = (root / path).read_text(encoding="utf-8")
    copied_send = re.search(r"(?<![A-Za-z0-9_])cnet_send(?:_and_close)?\(", source)
    if copied_send:
        raise SystemExit(f"copied {copied_send[0]}) returned to production source: {path}")
    if "chttp_cnet_retained_" not in source:
        raise SystemExit(f"retained-send ownership marker missing from production source: {path}")

helper = (root / "http_common/http/chttp_cnet_retained.h").read_text(encoding="utf-8")
for marker in (
    "cnet_send_buffer(",
    "cnet_send_buffer_and_close(",
    "cnet_send_slice(",
    "mem_wrap_external(",
    "mem_buffer_ref_count(",
):
    if marker not in helper:
        raise SystemExit(f"retained CNet helper marker missing: {marker}")
