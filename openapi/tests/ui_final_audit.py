"""Machine-check final OpenAPI UI cleanup and generic Web dependency boundaries."""
from pathlib import Path
import json
import re

ROOT = Path(__file__).resolve().parents[2]
OPENAPI = ROOT / "openapi"

def read(path):
    return (ROOT / path).read_text(encoding="utf-8")

def targets(directory):
    return json.loads(read(f"{directory}/module.json"))["targets"]


def links(target):
    return set(target.get("public", {}).get("deps", [])) | set(target.get("private", {}).get("deps", []))

removed = [
    "openapi/ui/app.js",
    "openapi/ui/index.html",
    "openapi/tests/ui_test.cjs",
    "openapi/ui/vendor/alpine-3.14.9.min.js",
    "openapi/ui/vendor/LICENSE.alpine.md",
    "openapi/ui/vendor/README.md",
    "openapi/ui/renderer.c",
    "openapi/ui/renderer.h",
]
for path in removed:
    assert not (ROOT / path).exists(), f"obsolete migration file remains: {path}"

assert (ROOT / "openapi/ui/vendor/htmx-4.0.0.min.js").is_file()
assert (ROOT / "openapi/ui/vendor/htmx-4.0.0.LICENSE").is_file()
assert (ROOT / "openapi/ui/vendor/HTMX.md").is_file()

templates = "\n".join(
    path.read_text(encoding="utf-8")
    for path in sorted((OPENAPI / "ui/templates").glob("*.html"))
)
for legacy in ("x-data=", "x-for=", "x-model=", "x-show=", "hx-on"):
    assert legacy not in templates, f"legacy/inline expression remains: {legacy}"

layout = read("openapi/ui/templates/layout.html")
assert 'src="/docs/htmx.js"' in layout
assert 'src="/docs/tryit.js"' in layout
assert not re.search(r'(?:src|href)=["\']https?://', layout)

server = read("openapi/examples/ui_server.c")
for removed_route in ("/docs/app.js", "/docs/alpine.js", "/docs/tryit/proxy"):
    assert removed_route not in server, f"obsolete/proxy route remains: {removed_route}"
for route in ("/docs/style.css", "/docs/htmx.js", "/docs/tryit.js", "/openapi.json"):
    assert route in server, f"final static route missing: {route}"
for generic_api in (
    "chttp_web_renderer_init",
    "chttp_web_render",
    "chttp_web_render_response",
):
    assert generic_api in server, f"OpenAPI UI does not use generic Web API: {generic_api}"

openapi_targets = targets("openapi")
assert "openapi_ui_renderer" not in openapi_targets
assert all("salts_jinja" not in links(target) for target in openapi_targets.values())

for path in list((OPENAPI / "src").rglob("*.c")) + \
            list((OPENAPI / "include").rglob("*.h")) + \
            list((OPENAPI / "examples").rglob("*.c")):
    source = path.read_text(encoding="utf-8")
    assert "jinja_cmeta" not in source, f"direct Jinja ownership remains: {path}"

assert "salts_jinja" not in links(targets("http_server")["chttp_server"])
ui_server_links = links(targets("openapi/examples")["openapi_ui_server"])
assert "chttp_app" in ui_server_links
assert ui_server_links.isdisjoint({"openapi_ui_renderer", "salts_jinja"})
assert "salts_jinja" in links(targets("app")["chttp_app"])

print("OpenAPI final cleanup and chhttp_app dependency audit passed")
