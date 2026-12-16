<p align="center">
  <a href="https://framework.dstrn.xyz" target="_blank"><img src="https://raw.githubusercontent.com/dstrn-xyz/docs/refs/heads/main/.images/text_logo.png" width="400"></a>
</p>
<p align="center">
a fully integrated javascript application framework built around architectural consistency, deterministic behavior, and performance.
</p>

<p align="center">
  <a href="https://github.com/dstrn-xyz/framework/actions"><img src="https://github.com/dstrn-xyz/framework/actions/workflows/tests.yml/badge.svg" alt="build status"></a>
  <img src="https://img.shields.io/badge/version-0.21.0-d3ac5f" alt="version">
  <a href="https://raw.githubusercontent.com/dstrn-xyz/docs/refs/heads/main/LICENSE"><img src="https://img.shields.io/badge/license-apache%202.0-blue.svg" alt="license"></a>
  <img src="https://img.shields.io/badge/established_in-2019-d3ac5f" alt="established in 2019">
  <a href="https://dstrn.xyz"><img src="https://img.shields.io/badge/copyright-dstrn-d46a6a" alt="copyright"></a>
</p>

<a name="about-dframework-transport-addon"></a>

## about dframework transport addon

prebuilt and source built native transport addon for [dframework](https://github.com/dstrn-xyz/framework).

the addon is a custom fork of [uWebSockets.js](https://github.com/uNetworking/uWebSockets.js) tuned for dframework's specific runtime needs. it exposes an HTTP/1.1 and WebSocket transport with SSL/TLS and compression support.

<a name="structure"></a>

# structure

```
dframework-binaries/
├── addon.cpp             # addon source
├── index.js              # node loader that exposes the matching .node file
├── src/
│   ├── build.mjs          # cross platform build script (clang/gcc/msvc, macos, linux, windows)
│   ├── install.mjs        # tries prebuilt first, falls back to source build
│   └── uws_src/           # uWebSockets.js sources needed to build
├── dist/                  # built dfws_<platform>_<arch>_<abi>.node files
├── tests/                 # transport unit tests
└── package.json
```

<a name="building"></a>

# building

to rebuild the addon for the current platform:

```bash
node src/build.mjs
```

compiles the c/uws sources plus `addon.cpp` against the running node headers. the build script automatically downloads the matching node headers into `.node_headers/` if not present. for offline environments, extract the node headers archive (from `nodejs.org/dist/v<version>/node-v<version>-headers.tar.gz`) directly into `.node_headers/` inside the project root before building. the output is `dist/dfws_<platform>_<arch>_<abi>.node` and is then consumed by `index.js`.

<a name="installing"></a>

# installing

the installer checks for an existing build under `dist/`. if none exists, it compiles from source using the platform compiler (clang on macOS, clang/gcc on linux, msvc on windows):

```bash
node src/install.mjs
```

the installer and the build script exit nonzero when the build fails or no output is produced, with the reason printed. a successful exit always means a usable addon was built.

<a name="platforms"></a>

# platforms

prebuilt binaries are published for darwin arm64 and x64, linux arm64 and x64 (glibc), and win32 x64 only. win32 arm64 is not supported and the loader rejects it. linux prebuilt binaries target glibc, so musl targets (for example alpine) must build from source on the target machine with `node src/install.mjs`. release asset file names carry no libc component (`dfws_<platform>_<arch>_<abi>.node`), so always confirm the libc of a linux target before using a prebuilt binary there.

the addon declares `engines.node >=22.0.0`. the tested and prebuilt node matrix is 22, 23, 24, 25 and 26.

<a name="api-contracts"></a>

# api contracts

the addon exports `version` (a string matching `package.json`, currently `0.21.0`) so loaders can detect version skew when present.

request objects are valid only during the request callback. retaining a request object after the callback returns is unsupported: header and url reads return `undefined` or empty values, and retained objects never alias later requests (each request gets its own object).

`onData` chunks and websocket message and close buffers are borrowed views over transport owned memory and are detached when the callback returns. copy synchronously inside the callback if the bytes must outlive it: a retained buffer reads as empty and detached afterwards. this contract is deliberate for performance: an owned copy per chunk measured about 19 percent extra server cpu on a 64 KiB upload path in local microbenchmarks, and framework consumers already copy synchronously in their transport layer.

if a javascript handler or callback throws, the addon logs the error to stderr and closes that socket instead of terminating the process. http handlers that already sent a response keep that response. websocket handlers that throw close the connection.

this wrapping covers synchronous throws from handlers and callbacks only. throws scheduled for later execution (microtasks, timers, promise continuations) never reach the wrapper and remain process-level `uncaughtException` errors under normal node semantics: applications must guard their own asynchronous work, because the addon deliberately does not swallow async throws globally.

pipelined requests are queued per socket up to 32 requests and 16 MiB of total queued head and body bytes. exceeding the byte cap closes the socket. the socket idle timeout stays armed while a pipelined body is collected.

websocket `compression` accepts the exported `DISABLED` and `SHARED_COMPRESSOR` constants and the vendored dedicated compressor/decompressor constants by value; any other value whose bits stay within the vendored compressor and decompressor masks follows the same negotiation path, while negative values and bits outside those masks throw a `TypeError`.

registering the same hostname with `addServerName` more than once replaces the per-name context (vendored semantics): each call is fully validated, and the latest valid registration wins.

<a name="distribution-model"></a>

# distribution model

in production, dframework's `npm install` flow fetches the matching `dfws_*.node` artifact directly from this repository's [releases](https://github.com/dstrn-xyz/binaries/releases) over tls. the artifact is named after the platform, architecture and node abi it was built against. no checksum manifest is published with releases, and the build script does not verify downloads against a checksum file: integrity relies on tls transport to the git host (macos binaries are additionally codesigned at build time)

<a name="license"></a>

# license

[apache 2.0](https://github.com/dstrn-xyz/docs/blob/main/LICENSE)

developed by dstrn. copyright 2019-2026 dstrn.
