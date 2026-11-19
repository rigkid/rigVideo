# rigVideo

![preview](examples/video/img/preview.png)

Video IO pack: webcam capture, file decode, filmstrip / still, ffmpeg CLI trim,
and page URL resolve. CODE ONLY, leaf.

Decode and webcam need no external executables. Page URL resolve
(`resolveMediaUrl` / `downloadMediaUrl`) shells out to pinned yt-dlp / qjs
tools; they are **opt-in**: configure with `-DRIGVIDEO_FETCH_TOOLS=ON` to
download them and deploy them beside the exe. The default is OFF, so
decode-only consumers ship no extra executables.

```cpp
auto& hub = rigkit::video::VideoHub::instance();
auto devices = hub.devices();
auto feed = hub.openWebcam(devices[0].index, 1280, 720);
```

Windows uses Media Foundation for decode when FFmpeg is off. Linux / Pi uses
V4L2 for cameras and FFmpeg for files when linked.

## Style

Format first-party `src/` and `examples/` with clang-format before commit (never `third_party/`).

```bash
./tools/format.sh
./tools/install-hooks.sh    # once per clone - pre-commit formats staged C/C++
```

Hooks only look for `clang-format` on PATH and warn, without formatting, when it is missing. Put it on PATH:

- **Windows:** install [LLVM](https://github.com/llvm/llvm-project/releases) (enable "Add LLVM to the system PATH"), or `winget install LLVM.LLVM`, then open a new shell. Confirm: `clang-format --version`.
- **macOS:** `brew install clang-format`
- **Linux:** `sudo apt install clang-format`

From a RigKit host checkout, `./tools/install-hooks.sh` wires every pack repo. Full policy: [RigKit packs Style](https://github.com/rigkid/RigKit/blob/main/packs/README.md#style).

[API/docs](https://rigkid.github.io/rigVideo/)
