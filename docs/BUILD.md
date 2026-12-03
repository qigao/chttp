# Build CHttp with Slate

## SDK inputs

Use the fields in [`.env.example`](../.env.example) to select exact published
upstream versions and matching SDK roots. Slate loads `.env` and gives process
environment values precedence. Keep credentials and local paths in `.env`.

Check out `v<VCPKG_CACHE_VERSION>` of vcpkg-cache. Use its
`scripts/restore-native-dependency.py resolve-release` to resolve the triplet's
lock under `cmake/dependencies`, then use `locked` to restore the payload from
the resolved URL and SHA-256. Set `VCPKG_INSTALLED_DIR` to the returned `root`.
The selected Slate compiler and platform determine the triplet.

Verify each original upstream SDK against its release manifest for the version,
platform, producer CI, asset size and SHA-256 before extracting to a fresh
directory. CI shares that verification and download across the matrix.
SaltsUtils 0.1.15 declares CMeta 0.1.14 from the immutable `CMETA_REF`. CI restores
the published CMeta package after checking that source, its vcpkg-cache version,
and the exact Base SDK receipt for the profile. The pinned upstream Python
preparation helper reads the input locks under `slates/dependencies/`.

Run `slate exec vcpkg-sync` with the selected cache checkout, version and
`VCPKG_TARGET_TRIPLET`. The workflow invokes the shared release resolver and
writes the lock and installation below `build/dependencies`. Use the
`root` from the resulting receipt as `VCPKG_INSTALLED_DIR`.
The upstream CLI requires `GH_TOKEN` or `GITHUB_TOKEN` in the process environment.

For CMeta, CNet and Utils, `slate exec sdk-prepare` qualifies the published
manifests and downloads the matrix archives once. Set `CHTTP_SDK_PROFILE`
(e.g. `windows-llvm-mingw-x64`) and the matching restored `SALTS_BASE_ROOT`,
then run `slate exec sdk-restore`. Slate verifies SHA-256 and unpacks the
archives into fresh version-specific directories under `build/dependencies`.
CHttp verifies the embedded SDK receipts before publishing their roots to CI.
Builds import the installed `share/slate/<name>/pkg.json` files via `libraries`.
[Upstream Slate workflow examples](https://github.com/qigao/slates-build/blob/v0.1.26/docs/examples.md)

## Build and test

Install [Slate 0.1.26](https://github.com/qigao/slates-build/releases/tag/v0.1.26),
Ninja and Python 3 on `PATH`. Windows TLS tests use PowerShell 7.4 or later
to redirect the byte stream from `slate fs cat` into PEM fixtures. Use `python` on Windows or `python3` on POSIX.
Native OpenAPI tests also require Node.js and the packages in
`openapi/tests/requirements-conformance.txt`.

| Profile | Selectors for the native test and benchmark graph | Extra input |
| --- | --- | --- |
| Windows x64 LLVM-MinGW | `--preset benchmark --platform windows-x64 --compiler llvm-mingw` | `LLVM_MINGW_ROOT` |
| Windows x64 MSVC | `--preset msvc-benchmark` | `VSDEVCMD_BAT` |
| Linux x64 Clang | `--preset benchmark --platform linux-x64 --compiler clang` | Matching Linux Clang SDKs |
| Linux x64 GCC | `--preset benchmark --platform linux-x64 --compiler gcc` | Matching Linux GCC SDKs |
| Linux x64 Clang TSan | `--preset tsan` | TSan SDKs and vcpkg debug libraries |
| macOS ARM64 | `--preset benchmark --platform macos-arm64 --compiler clang` | Apple Clang and ARM64 SDKs |
| Android ARM64 or x64 | `--preset release --platform android-arm64` or `--platform android-x64` | API 26 target SDKs and `ANDROID_NDK_TOOLCHAIN_DIR` |

Use the same selectors for `slate doctor`, `slate build`, `slate test` and
`slate install`. This sequence selects LLVM-MinGW on Windows.

```sh
slate doctor --preset benchmark --compiler llvm-mingw
slate build --preset benchmark --compiler llvm-mingw
slate test --preset benchmark --compiler llvm-mingw
slate install --preset benchmark --compiler llvm-mingw --target chttp_sdk --components runtime,dev --prefix out/chttp-sdk
```

Use `tests` or `msvc-tests` for native tests without benchmarks, and `release`
or `msvc-release` for the production graph. Generic `debug` and `debug-tests`
presets select debug vcpkg libraries. For Linux Clang ASan/UBSan use
`asan-ubsan` with the corresponding instrumented dependencies.
`slate test --list` shows the tests selected by a preset.
`--filter` matches a test-name substring and `--label benchmark` selects the
benchmark entries. Choose a fresh build directory after switching SDKs or ABI.

Set `TURBOWASM_ROOT` to a matching TurboWasm SDK to run the generated App WASM
service test. Use `slate test --preset wasm-tests --filter chttp_service_wasm_http_test`
with GNU-style compilers, or select `msvc-wasm-tests` for MSVC.

`ANDROID_NDK_TOOLCHAIN_DIR` is the NDK host directory that contains `bin` and
`sysroot`, such as `toolchains/llvm/prebuilt/linux-x86_64` under the NDK. Android
CI builds and installs both target ABIs. Device runtime coverage requires a
separate device run.

## Install and consume

`chttp_sdk` stages the CHttp SDK with its public headers, native libraries,
and runtime dependencies. The archive layout is relative to the install
prefix. For a Slate consumer, import `share/slate/chttp_sdk/pkg.json` and
depend on `chttp_sdk`. The component packages are `chttp_client`, `chttp_server`,
`chttp_app`, `chttp_s3`, and `chttp_cjwt`. See the [consumer example](../README.md#using-the-installed-sdk).

Windows library filenames are part of the runtime ABI. The artifact naming
template keeps the `lib` prefix for LLVM-MinGW and unprefixed filenames for
MSVC. Both toolchains use the `.def` beside each shared module for CHttp
exports. LLVM-MinGW disables automatic exports. The linked llhttp archive
also declares its own exports in the client and server DLLs.

CI restores exact SDK inputs, builds the complete Slate graph, runs the native
Slate suites, and archives the SDK and provenance for each profile.
[CI matrix](../.github/ci/sdk-matrix.json)
