# RoseWire

RoseWire is a small peer-to-peer chat and file-sharing app. Messages and files
are encrypted between peers. When two people can connect directly, traffic goes
straight between them. When they can't, relays pass along encrypted data without
being able to read it.

It is still early alpha. Linux is the main platform. There is an unsigned
Windows preview, but no installer, no code signing, and no macOS build. The
Windows build has only been tested under Wine so far.

![RoseWire](docs/screenshot.png)

## Try it

Grab the latest alpha from [rosewire.network](https://rosewire.network/#releases).
The client checks for signed updates when it starts and every 15 minutes.

Create an account in the app, save your recovery codes, and join `#RoseWire`
from the channel list. There is no web sign-up.

## Build

You need CMake, Ninja or Make, a C++20 compiler, libsodium, libdatachannel,
libcurl, and OpenSSL. The GUI also needs GLFW 3 and OpenGL 3.3.

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build
```

Then run:

```sh
./build/rosewire
```

For a headless/server build:

```sh
cmake -S . -B build -G Ninja -DROSEWIRE_BUILD_GUI=OFF -DCMAKE_BUILD_TYPE=Release
cmake --build build --target rosewire-bootstrap rosewire-headless
```

The account service needs Go and PostgreSQL. Local setup is in
[`deploy/`](deploy/) and [`services/control/README.md`](services/control/README.md).

## Tests

```sh
ctest --test-dir build --output-on-failure
cd services/control && go test ./...
```

A local 200-client TCP load test has passed with zero missing messages. WebRTC,
TURN, and hosted rooms still need testing at that scale.

## Rough edges

The network and account model are in place, but this is not launch-ready.
Hosted rooms are ephemeral and public-only. Private hosted rooms, better abuse
tooling, physical Windows testing, installers, and launch docs are still
missing. Channel key recovery requires an admin rotation if every key holder is
offline.

More detail is in [`AGENTS.md`](AGENTS.md) and [`docs/`](docs/).

## License

GPL-3.0. See [`LICENSE`](LICENSE).

Source: [github.com/SarahRoseLives/RoseWire2.0](https://github.com/SarahRoseLives/RoseWire2.0)
