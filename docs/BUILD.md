# Build CHttp with Slate

## SDK inputs

Use the fields in [`.env.example`](../.env.example) to select exact published
upstream versions and matching SDK roots. Slate loads `.env` and gives process
environment values precedence. Keep credentials and local paths in `.env`.

Set `VCPKG_CACHE_REPOSITORY_ROOT` to a clean checkout of
`v<VCPKG_CACHE_VERSION>` and set `VCPKG_TARGET_TRIPLET` to the triplet in the
[CI matrix](../.github/ci/sdk-matrix.json) for your compiler and platform.
Run `slate exec vcpkg-sync` with `GH_TOKEN` or `GITHUB_TOKEN` in the process
environment. The workflow uses the upstream resolver and restores the locked
archive under `build/dependencies`. Set `VCPKG_INSTALLED_DIR` to the reported
`root`.

Set `SALTS_BASE_ROOT` to the published SaltsBase SDK for the same profile.
Restore the original archive using the published release manifest and its
producer, size and SHA-256. The Base root must contain
`sdk-restore-receipt.json`. CI uses the preparation and restore commands from
the pinned CMeta source for Base, vcpkg and compiler inputs.

Set `CHTTP_SDK_PROFILE` to the matching `sdk` entry from the matrix. With
GitHub CLI authentication and curl available, run `slate exec sdk-prepare`
and then `slate exec sdk-restore`. The prepare workflow verifies each
published release, producer attempt and archive digest. Restore verifies the
downloaded archives against the qualified manifests and checks the exact
Base and CMeta receipts expected by SaltsUtils. The destination directories
under `build/dependencies` must be fresh. Use the printed
`CMETA_ROOT`, `SALTS_CNET_ROOT` and `SALTS_UTILS_ROOT` in `.env`.
CI sets `CHTTP_SDK_PROFILE=all` for preparation and passes that job's input
artifact to each profile, including when a failed matrix job is rerun.
The repository's version variables match `.env.example`; dispatch inputs can
select another complete published SDK set.

## Build and test

Install [Slate 0.1.26](https://github.com/qigao/slates-build/releases/tag/v0.1.26),
Ninja and Python 3 on `PATH`. Use `python` on Windows or `python3` on POSIX.
Native OpenAPI tests also require Node.js and the packages in
`openapi/tests/requirements-conformance.txt`.

| Profile | Selectors for the native test and benchmark graph | Extra input |
| --- | --- | --- |
| Windows x64 or ARM64 LLVM-MinGW | `--preset benchmark --compiler llvm-mingw` | `LLVM_MINGW_ROOT` |
| Windows x64 MSVC | `--preset msvc-benchmark --compiler msvc` | Release-mode MSVC SDKs and `VSDEVCMD_BAT` |
| Windows ARM64 MSVC | `--preset msvc-benchmark-arm64 --compiler msvc` | Native ARM64 MSVC tools, matching SDKs and `VSDEVCMD_BAT` |
| Linux x64 or ARM64 Clang | `--preset benchmark --compiler clang` | Clang, `llvm-ar`, and matching SDKs |
| Linux x64 or ARM64 GCC | `--preset benchmark --compiler gcc` | GCC and matching SDKs |
| Linux x64 Clang TSan | `--preset tsan --compiler clang` | TSan SDKs for each upstream library |
| macOS ARM64 | `--preset benchmark --platform macos-arm64 --compiler clang` | Apple Clang, `llvm-ar` on PATH, and ARM64 SDKs |
| Android ARM64 or x64 | `--preset release --platform android-arm64` or `--platform android-x64` | API 26 target SDKs and `ANDROID_NDK_TOOLCHAIN_DIR` |

Use the same selectors for `slate doctor`, `slate build`, `slate test` and
`slate install`. This sequence selects LLVM-MinGW on Windows.

```sh
slate doctor --preset benchmark --compiler llvm-mingw
slate build --preset benchmark --compiler llvm-mingw
slate test --preset benchmark --compiler llvm-mingw
slate install --preset benchmark --compiler llvm-mingw --target chttp_sdk --components runtime,dev --prefix out/chttp-sdk
```

Use `tests` for native tests and `release` for the production graph. The MSVC, GCC and sanitizer presets require a separately matched SDK set. Generic `debug` and `debug-tests`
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
CI builds and installs both target ABIs and checks each installed shared
library's ELF load segments for at least 16 KiB alignment. Device runtime
coverage requires a separate device run.
[Android page size requirements](https://developer.android.com/guide/practices/page-sizes)

## Install and consume

`chttp_sdk` stages the CHttp SDK with its public headers, native libraries,
and runtime dependencies. The archive layout is relative to the install
prefix. For a Slate consumer, import `share/slate/chttp_sdk/pkg.json` and
depend on `chttp_sdk`. The component packages are `chttp_client`, `chttp_server`,
`chttp_app`, `chttp_s3`, and `chttp_cjwt`. See the [consumer example](../README.md#using-the-installed-sdk).

Windows library filenames are part of the runtime ABI. The artifact naming
template keeps the `lib` prefix for LLVM-MinGW. MSVC uses the existing
unprefixed filenames and explicit export lists beside the four shared modules.

CI restores exact SDK inputs, builds the complete Slate graph, runs the native
Slate suites, and archives the SDK and provenance for each profile.
[CI matrix](../.github/ci/sdk-matrix.json)
