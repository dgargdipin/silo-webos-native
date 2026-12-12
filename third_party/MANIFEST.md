# third_party — vendoring manifest

Committed (vendored single headers). SHA-256 computed over the vendored
files as committed (`sha256sum <file>` in this repo):

| File | Project | Version | Source | SHA-256 | License |
|---|---|---|---|---|---|
| `doctest/doctest.h` | doctest (unit test framework) | 2.4.11 (`DOCTEST_VERSION_MAJOR/MINOR/PATCH` = 2/4/11 in header) | <https://github.com/doctest/doctest> (release `v2.4.11`) | `44faa038e9c3f9728efbda143748d01124ea0a27f4bf78f35a15d8fab2e039fb` | MIT (header: "Distributed under the MIT Software License") |
| `httplib/httplib.h` | cpp-httplib (HTTP server, `src/platform/debug_server.cpp`) | 0.14.3 (`CPPHTTPLIB_VERSION "0.14.3"`) | <https://github.com/yhirose/cpp-httplib> | `2b857880236a38a64383e72e19d5af5a1b9a8f856884435ad2f4940cbcc4229a` | MIT (header: "MIT License", © 2023 Yuji Hirose) |
| `nlohmann/json.hpp` | nlohmann/json (JSON, `src/platform/debug_server.cpp`) | 3.11.3 (`NLOHMANN_JSON_VERSION_*` = 3/11/3) | <https://github.com/nlohmann/json> | `9bea4c8066ef4a1c206b2be5a36302f8926f7fdc6087af5d20b417d0cf103ea6` | MIT (`SPDX-License-Identifier: MIT`, © 2013–2023 Niels Lohmann) |

FFmpeg and libass are **not vendored** (build artifacts under
`ffmpeg/`, `ffmpeg-host/`, `libass/`, `libass-host/`, `deps/` are
gitignored). They are fetched and built — with pinned versions and
SHA-512s for the source tarballs — by `tools/build-ffmpeg.sh`; see that
script's header for the pins (FFmpeg 8.1.2, libass 0.17.3, plus bundled
fribidi 1.0.16 / harfbuzz 14.2.0 for the cross build).
