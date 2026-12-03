# CHttp

[![CI](https://github.com/qigao/chttp/actions/workflows/ci.yml/badge.svg)](https://github.com/qigao/chttp/actions/workflows/ci.yml)
[![License](https://img.shields.io/github/license/qigao/chttp)](LICENSE)

C11/C++17 HTTP clients and servers, JSON-RPC, S3, WebSocket, server-driven HTML,
and OpenAPI tooling built on the Salts libraries.

CHttp owns HTTP and application protocol policy. CNet owns connection progress
and TLS; SaltsBase owns NativeIO and platform primitives; CMeta owns metadata,
plugins and CFlow execution; SaltsUtils supplies DataBind, IDL and Jinja.

## Upstream dependency versions

| Release input | SDK root | Responsibility |
| --- | --- | --- |
| `SALTS_BASE_VERSION=0.1.16` | `SALTS_BASE_ROOT` | Core, NativeIO, parsers, TinyTest |
| `CMETA_VERSION=0.1.14` | `CMETA_ROOT` | CMeta, CFlow, CSTL, plugins |
| `SALTS_CNET_VERSION=0.1.28` | `SALTS_CNET_ROOT` | CNet and Crypto |
| `SALTS_UTILS_VERSION=0.1.15` | `SALTS_UTILS_ROOT` | DataBind, IDL, Jinja |
| `VCPKG_CACHE_VERSION=0.1.9` | `VCPKG_INSTALLED_DIR` | Third-party packages and compiler contract |

Use [`.env.example`](.env.example) to set the exact upstream versions and refs
for SDK restoration. Slate reads the SDK roots and toolchain paths from `.env`
and accepts process environment overrides. Each SDK root must match the selected
compiler, architecture and instrumentation. The platform and compiler select the
vcpkg triplet within `VCPKG_INSTALLED_DIR`.

SaltsUtils 0.1.15 declares CMeta 0.1.14 from immutable ref
`cd8d0a17f0f7bdd760e42444e5fe68f0343656d8`, built against Base 0.1.16.
CI restores the published CMeta SDK after matching its source and Base archive
to that composition. CMeta 0.1.14 supports asynchronous IOCP FLUSH through a
bounded backend work object.

SaltsUtils 0.1.15 supplies IDL generation. `vendor/cjwt` implements JWT/JWE
using the public Salts::Crypto key, signature and symmetric APIs. HTTP and S3
digest helpers use the same target. CHttp does not compile, discover or link
cryptographic backends directly.

See [the migration decision and validation record](docs/SPLIT_SDK_MIGRATION.md)
and [build instructions](docs/BUILD.md).

## Modules

| Module | Slate target | Public entry points |
| --- | --- | --- |
| App (generated services + server-driven Web) | `chttp_app` | `<chttp_app/app.h>` |
| HTTP / RPC client | `chttp_client` | `<http_client/http.h>`, `<http_client/rpc.h>` |
| HTTP / RPC engine primitives | `chttp_server` | `<http_server/http.h>`, `<http_server/rpc.h>` |
| S3 client | `chttp_s3` | `<s3/s3.h>` |
| JWT / JWS / JWK / JWE | `chttp_cjwt` (static) | `<cjwt/cjwt.h>` |

Client and Server each contain their own RPC-side implementation and link independently. S3 is a separate module built on `CHttp::Client`.

`chttp_cjwt` installs the same cjwt archive used by the HTTP server and links
Salts::Crypto. Applications link this target and include
`<cjwt/cjwt.h>` from C11 or C++17; private provider headers and targets are not
part of the SDK. It exposes cjwt's existing algorithms, ownership and error
codes, and creates no new HTTP runtime. Release SDKs predating this export must
be rebuilt before consumers use the target.

### App entry point

Server applications include `<chttp_app/app.h>` (C11) or
`<chttp_app/application.hpp>` (C++17) and link `CHttp::App`. Application owns
the HTTP engine and a CMeta ACE Component graph. Controllers declare reflected
actions or generated DataBind MethodPlans; Services are injected through
canonical CMeta interfaces; ordered Interceptors surround HTTP dispatch.
Application owns a bounded worker pool for Controller/Service methods, DTO
conversion, Web rendering, upload/source/WS callbacks and terminal observers.
Actions receive a scoped Invocation with copied response staging and detached
Session intents while native owners continue protocol progress.

The public programming model is Application / Controller / Service. Manual
`chttp_service` mounting and Server route/middleware/RPC registration are now
internal implementation APIs. This is a source-breaking migration: rebuild
applications, install into a clean SDK prefix and replace manual registration
and Exchange/native response access with Controller/Invocation descriptors.
There are no compatibility aliases. Server remains the protocol engine and
retains HTTP/1.1, HTTP/2, TLS, sessions, streaming, WebSocket and RPC semantics.

Start with the buildable [C example](app/examples/application.c),
[C++ RAII example](app/examples/application.cpp), or the
[OpenAPI UI Controller](openapi/examples/ui_server.c).
[Application contracts](app/README.md#application-controller-and-service) and
the [design decision](docs/HTTP_APPLICATION_DESIGN.md) describe ownership,
reflection admission, interception and migration. Existing engine fixtures live
under their owning modules' tests; they are not public application examples.

Install into a clean SDK prefix so removed public headers are not shipped.
Rollback restores the preceding SDK and rebuilds consumers against it.

## Repository layout

```text
http_client/  include/http_client/  src/  rpc/  tests/
http_server/  include/http_server/  src/  rpc/  tests/  examples/
http_common/  include/http_common/  http/  rpc/  tests/
app/          include/chttp_app/  src/  tests/  examples/  benchmarks/
s3/           include/s3/  src/  tests/
openapi/      OpenAPI generation support
vendor/       local third-party integration
```

`http_common/` owns shared HTTP/RPC protocol types and mechanisms only. It does not own client/server application state and is not exported as an independent public package target.

## HTTP server features

The server supports Cookie Session plus global and route-level middleware. RPC shares the same initialized `chttp_server`: attach its bounded registry with `chttp_server_rpc_configure()` and register methods before startup.

See:

- [HTTP server](http_server/README.md)
- [HTTP client](http_client/README.md)
- [S3 client](s3/README.md)

## CHttp::App

[CHttp::App](app/README.md) is the optional native-C server-driven web
application layer. It combines CHTTP routing, middleware, sessions, security,
deferred responses and streaming with typed CMeta models and Jinja CMeta
server-side rendering.

It supports full-page SSR, HTMX-style fragment responses, bounded form
handling, Session-backed CSRF and flash messages, browser security policy,
Session-regenerated browser principals, protected-route authorization, safe
local login return targets, static asset/application-shell mounts, deferred
worker rendering, and SSE. Credential verification, password hashing, MFA,
identity-provider protocols, and account persistence remain application or
integration concerns.

Reference applications live in `app/examples/`. The authenticated application
example demonstrates login, Session fixation defense, explicit authorization,
asset serving, ordinary/HTMX rendering, and logout end to end. OpenAPI UI is a
qualification application on the same generic Web layer. CHttp::App remains
intentionally server-driven rather than a client-side framework or Wt-style
widget toolkit.

## OpenAPI

The [OpenAPI generator](openapi/README.md) produces OpenAPI 3.1 documents from C source annotations. The OpenAPI guide covers generating and serving the example documents.

## Build and test

Install Slate 0.1.26, Ninja and Python 3. Set the matching SDK and compiler
paths in `.env`. The native OpenAPI tests also require Node.js and
`openapi/tests/requirements-conformance.txt`.

```sh
slate doctor --preset release
slate build --preset release
slate test --preset tests
slate test --preset benchmark --label benchmark
slate install --preset release --target chttp_sdk --components runtime,dev --prefix out/chttp-sdk
```

Use `msvc-release` and `msvc-tests` for Windows MSVC. On Linux x64 select
`--compiler clang` or `--compiler gcc`. The macOS ARM64 graph uses Apple Clang.
Use `--platform android-arm64` or `--platform android-x64` for Android API 26 cross
builds. Linux Clang also has `tsan` and `asan-ubsan` presets. See the
[build guide](docs/BUILD.md) for the SDK inputs and matching selectors.

## Using the installed SDK

Declare the installed package in the consuming project's `slate.json`. Set
`CHTTP_ROOT` to the installation prefix for the consumer's platform and ABI.

```json
{
  "env": ["CHTTP_ROOT"],
  "libraries": ["${envPath:CHTTP_ROOT}/share/slate/chttp_sdk/pkg.json"]
}
```

Add `chttp_sdk` to the consuming target's `deps`. The same install includes
component manifests under `share/slate/<target>/pkg.json` and matching
pkg-config metadata under `lib/pkgconfig`. Keep the install layout together
when moving or archiving the SDK.

## Runtime boundaries

CHTTP follows the same explicit system rules as Salts:

- connection/session ownership is explicit;
- async work is bounded;
- shutdown and drain are explicit operations;
- protocol errors propagate through stable domain/runtime boundaries;
- no hidden product/session state is inserted below the public HTTP/RPC layer;
- no alternate runtime is selected when a configured dependency fails.

## Relationship to downstream projects

CHTTP is intended to be reused by higher layers such as TurboFlow, Flowie, service applications, and product adapters. Those projects own their business/session/workflow semantics; CHTTP owns only the HTTP-family protocol and service infrastructure.

## Contributing

Read [AGENTS.md](AGENTS.md), keep protocol and ownership contracts explicit,
and add regression coverage to the owning module's existing test suite.

## License

See [LICENSE](LICENSE) and
[third-party notices](THIRD_PARTY_NOTICES.md).
