"""Enforce the generated form adapter's DataBind boundary."""

from pathlib import Path
import sys


source = Path(sys.argv[1]).read_text(encoding="utf-8")
for required in (
    "data_bind_http_method_plan_binding",
    "data_bind_binding_plan_bind_inputs",
    "DataBindBindingProvider",
    "entry->address.name",
):
    if required not in source:
        raise SystemExit(f"generated form adapter must contain: {required}")

for forbidden in (
    "data_bind_create_from_text",
    "data_bind_create_from_file",
    "json_storage",
    "chttp_web_json_writer",
):
    if forbidden in source:
        raise SystemExit(f"generated form adapter must not use compatibility/schema bridge: {forbidden}")
